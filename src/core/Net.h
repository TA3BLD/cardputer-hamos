// WiFi + NTP. Non-blocking: call tick() from the main loop.
#pragma once
#include <string>
#include <vector>

namespace net {
void begin();        // (re)connect using the wifi_ssid / wifi_pass settings
bool enabled();      // WiFi switched on ("wifi_on", default 1; off: the radio is off)
void off();          // radio off to save the battery (begin() turns it on again)
void tick();
bool configured();
bool connected();
bool timeValid();    // true once the clock has been set (NTP or GPS)
std::string address();   // this device's IP address, "" when not connected
std::string hostname();  // name on the local network ("hamos" -> http://hamos.local)
std::string ssid();      // network joined, "" when not connected
int rssi();              // signal in dBm, 0 when not connected

// Looking for networks (takes a few seconds, in the background).
struct Network {
    std::string ssid;
    int rssi = 0;
    bool open = false;      // no password
};
void scanStart();
bool scanning();
const std::vector<Network>& scanResults();     // strongest first, each name once

// Saved networks (up to 5, in config.txt). The chosen one (wifi_ssid) is joined
// at start; if it does not answer within 20 s, the strongest other saved
// network in range is joined instead (the choice stays for the next start).
struct Saved {
    std::string ssid, pass;
};
std::vector<Saved> saved();                 // newest first
bool isSaved(const std::string& ssid);
void remember(const std::string& ssid, const std::string& pass);    // begin() does it for the chosen one
void forget(const std::string& ssid);       // the chosen one: the next saved one takes its place
void use(const std::string& ssid);          // chooses a saved network and joins it
long long utcMillis();   // milliseconds since 1970 (UTC); only meaningful when timeValid()
}
