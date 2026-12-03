#include "Net.h"
#include <Arduino.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <algorithm>
#include <ctime>
#include <sys/time.h>
#include "Config.h"

namespace net {

static bool hasCredentials = false;
static bool ntpStarted = false;
static bool mdnsStarted = false;
static bool scanRunning = false;
static bool resumeAfterScan = false;
static std::vector<Network> found;
// The network being joined (the chosen one, or a saved one in its place), and
// the fallback: when the chosen network has not answered after a while, a
// scan looks for the strongest other saved network in range.
static std::string joiningSsid, joiningPass;
static uint32_t joinStartMs = 0;
static bool fallbackDone = false, fallbackScan = false;
constexpr uint32_t kFallbackAfterMs = 20000;

// ---- saved networks: wifi_s1..wifi_s5 / wifi_p1..wifi_p5 in config.txt ----
constexpr int kSlots = 5;
static std::vector<Saved> loadList() {
    std::vector<Saved> l;
    for (int i = 1; i <= kSlots; i++) {
        std::string ssid = config::get("wifi_s" + std::to_string(i));
        if (!ssid.empty()) l.push_back({ssid, config::get("wifi_p" + std::to_string(i))});
    }
    return l;
}
static void storeList(const std::vector<Saved>& l) {
    for (int i = 1; i <= kSlots; i++) {
        std::string k = std::to_string(i);
        if ((size_t)i <= l.size()) {
            config::set("wifi_s" + k, l[(size_t)i - 1].ssid);
            config::set("wifi_p" + k, l[(size_t)i - 1].pass);
        } else {
            config::erase("wifi_s" + k);
            config::erase("wifi_p" + k);
        }
    }
}

std::vector<Saved> saved() { return loadList(); }
bool isSaved(const std::string& ssid) {
    for (const Saved& n : loadList())
        if (n.ssid == ssid) return true;
    return false;
}

void remember(const std::string& ssid, const std::string& pass) {
    if (ssid.empty()) return;
    std::vector<Saved> l = loadList();
    if (!l.empty() && l[0].ssid == ssid && l[0].pass == pass) return;     // nothing new
    l.erase(std::remove_if(l.begin(), l.end(), [&](const Saved& n) { return n.ssid == ssid; }), l.end());
    l.insert(l.begin(), {ssid, pass});                  // the newest first
    if (l.size() > (size_t)kSlots) l.resize(kSlots);
    storeList(l);
    config::save();
}

void forget(const std::string& ssid) {
    std::vector<Saved> l = loadList();
    l.erase(std::remove_if(l.begin(), l.end(), [&](const Saved& n) { return n.ssid == ssid; }), l.end());
    storeList(l);
    if (config::get("wifi_ssid") == ssid) {             // it was the chosen one: the next saved one, or none
        if (l.empty()) {
            config::erase("wifi_ssid");
            config::erase("wifi_pass");
        } else {
            config::set("wifi_ssid", l[0].ssid);
            config::set("wifi_pass", l[0].pass);
        }
        config::save();
        begin();
    } else {
        config::save();
    }
}

void use(const std::string& ssid) {
    for (const Saved& n : loadList())
        if (n.ssid == ssid) {
            config::set("wifi_ssid", n.ssid);
            if (n.pass.empty()) config::erase("wifi_pass");
            else config::set("wifi_pass", n.pass);
            config::save();
            begin();
            return;
        }
}

static void startJoin(const std::string& ssid, const std::string& pass) {
    joiningSsid = ssid;
    joiningPass = pass;
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(hostname().c_str());
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid.c_str(), pass.c_str());
}

std::string hostname() {
    std::string h;
    for (char c : config::get("hostname", "hamos")) {       // letters, digits and '-' only
        if (isalnum((unsigned char)c)) h += (char)tolower((unsigned char)c);
        else if (c == '-' && !h.empty()) h += c;
    }
    return h.empty() ? "hamos" : h;
}

void begin() {
    std::string ssid = config::get("wifi_ssid");
    std::string pass = config::get("wifi_pass");
    hasCredentials = !ssid.empty();
    ntpStarted = false;
    if (mdnsStarted) MDNS.end();
    mdnsStarted = false;
    WiFi.disconnect();
    fallbackDone = fallbackScan = false;
    joinStartMs = 0;
    if (!enabled()) {                   // switched off: the radio off too (Bluetooth then has it alone)
        hasCredentials = false;
        WiFi.mode(WIFI_OFF);
        return;
    }
    if (!hasCredentials) return;
    remember(ssid, pass);           // however it was set (Settings, WiFi app, setup, web): it is saved
    joinStartMs = millis() | 1;
    startJoin(ssid, pass);
}

bool enabled() { return config::get("wifi_on", "1") != "0"; }

void off() {
    WiFi.disconnect();
    WiFi.mode(WIFI_OFF);
    hasCredentials = false;
}

void tick() {
    if (!ntpStarted && connected()) {
        configTime(0, 0, "pool.ntp.org", "time.google.com");   // system clock in UTC
        ntpStarted = true;
    }
    // http://hamos.local on the network (mDNS); started again after the link comes back.
    static uint32_t mdnsTried = 0;
    if (connected() && !mdnsStarted && (mdnsTried == 0 || millis() - mdnsTried > 10000)) {
        mdnsTried = millis() | 1;
        mdnsStarted = MDNS.begin(hostname().c_str());
        if (mdnsStarted) MDNS.addService("http", "tcp", 80);
    } else if (!connected() && mdnsStarted) {
        MDNS.end();
        mdnsStarted = false;
    }
    // The chosen network has not answered for a while: look for another saved one (once per begin()).
    if (hasCredentials && !connected() && joinStartMs && !fallbackDone && !scanRunning &&
        millis() - joinStartMs > kFallbackAfterMs) {
        fallbackDone = true;
        if (loadList().size() > 1) {
            fallbackScan = true;
            scanStart();
        }
    }
    if (scanRunning) {
        int n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) return;
        scanRunning = false;
        found.clear();
        for (int i = 0; i < n; i++) {
            Network w;
            w.ssid = WiFi.SSID(i).c_str();
            w.rssi = WiFi.RSSI(i);
            w.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
            if (w.ssid.empty()) continue;                       // hidden network
            bool seen = false;
            for (Network& o : found)
                if (o.ssid == w.ssid) {
                    seen = true;
                    if (w.rssi > o.rssi) o = w;
                }
            if (!seen) found.push_back(w);
        }
        std::sort(found.begin(), found.end(), [](const Network& a, const Network& b) { return a.rssi > b.rssi; });
        WiFi.scanDelete();
        if (fallbackScan) {                 // the chosen network did not answer: the strongest saved one in range
            fallbackScan = false;
            std::vector<Saved> l = loadList();
            for (const Network& w : found) {
                auto it = std::find_if(l.begin(), l.end(), [&](const Saved& n) { return n.ssid == w.ssid; });
                if (it != l.end() && it->ssid != joiningSsid) {
                    resumeAfterScan = false;
                    startJoin(it->ssid, it->pass);
                    break;
                }
            }
        }
        if (resumeAfterScan) {
            resumeAfterScan = false;
            if (!connected() && !joiningSsid.empty()) startJoin(joiningSsid, joiningPass);   // back to trying it
        }
    }
}

void scanStart() {
    if (scanRunning) return;
    if (WiFi.getMode() == WIFI_OFF) WiFi.mode(WIFI_STA);
    // Still trying to join a network (maybe a wrong name or password): those
    // attempts make the scan fail, so pause them for the scan.
    if (hasCredentials && !connected()) {
        WiFi.disconnect();
        resumeAfterScan = true;
    }
    scanRunning = WiFi.scanNetworks(true) == WIFI_SCAN_RUNNING;
    if (!scanRunning) {                 // the scan did not start: do not stay disconnected for it
        fallbackScan = false;
        if (resumeAfterScan && !joiningSsid.empty()) startJoin(joiningSsid, joiningPass);
        resumeAfterScan = false;
    }
}
bool scanning() { return scanRunning; }
const std::vector<Network>& scanResults() { return found; }
std::string ssid() { return connected() ? std::string(WiFi.SSID().c_str()) : ""; }
int rssi() { return connected() ? (int)WiFi.RSSI() : 0; }

bool configured() { return hasCredentials; }
bool connected() { return WiFi.status() == WL_CONNECTED; }
bool timeValid() { return time(nullptr) > 1700000000; }
long long utcMillis() {
#ifdef HAMOS_SIM
    return sim_utc_ms();
#else
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
#endif
}

std::string address() { return connected() ? std::string(WiFi.localIP().toString().c_str()) : ""; }

}  // namespace net
