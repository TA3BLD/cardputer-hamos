#include "Ble.h"
#include <Arduino.h>
#include <deque>
#include <string>
#ifndef HAMOS_SIM
// Before Lang.h: NimBLE's templates use T() themselves, which the T("...")
// translation macro would take over.
#include <NimBLEDevice.h>
#endif
#include "Lang.h"
#include "PhoneApi.h"
#include "lib/Cat.h"

#ifdef HAMOS_SIM
// ---- simulator: a radio that is always there ----
std::deque<uint8_t> sim_ble_from_radio;     // the script puts the radio's answers here
std::string sim_ble_to_radio;               // what HamOS wrote

namespace ble {
namespace {
bool on = false;
}
void ic705Start() { on = true; }
void ic705Stop() { on = false; }
Link ic705State() { return on ? Link::Ready : Link::Off; }
std::string ic705Status() { return on ? "IC-705 connected" : ""; }
bool ic705Write(const uint8_t* d, size_t n) {
    if (!on) return false;
    sim_ble_to_radio.append((const char*)d, n);
    return true;
}
size_t ic705Read(uint8_t* buf, size_t max) {
    size_t n = 0;
    while (on && n < max && !sim_ble_from_radio.empty()) {
        buf[n++] = sim_ble_from_radio.front();
        sim_ble_from_radio.pop_front();
    }
    return n;
}
// The simulator talks to phoneapi directly (devsim: over a pseudo terminal).
void meshStart() {}
void meshStop() {}
bool meshConnected() { return phoneapi::active(); }
bool meshAdvertising() { return false; }
std::string meshName() { return "HamOS_5a3c"; }
std::string meshStatus() { return ""; }
size_t ramUsed() { return 0; }
uint32_t appRead() { return phoneapi::taken(); }
void tick() { phoneapi::tick(); }
}  // namespace ble

#else
// NimBLE instead of the built-in (Bluedroid) BLE library: about half the RAM,
// so Bluetooth, WiFi and the apps fit together; it can also be switched off
// again and gives its memory back. (NimBLEDevice.h is included at the top.)
#include <mutex>
#include "System.h"

// Arduino's start-up frees the Bluetooth controller's memory for good unless
// btInUse() says yes; it is defined weakly twice in the core (true and false),
// so which one is linked would depend on the link order. Settled here.
extern "C" bool btInUse() { return true; }

namespace ble {

namespace {

// Bluetooth callbacks run in the Bluetooth task: the queues they share with the
// main loop are guarded by a mutex (not a spinlock: they allocate memory).
std::mutex mtx;
bool stackUp = false;
std::string stackError;
std::deque<uint8_t> rx;
volatile Link state = Link::Off;
volatile bool wanted = false, granted = false, disconnected = false;
volatile int pairReply = -1;
NimBLEClient* client = nullptr;
NimBLERemoteCharacteristic* chr = nullptr;
TaskHandle_t task = nullptr;
std::string statusText;
uint16_t chunk = 20;

char deviceName[16] = "";

// RAM the Bluetooth stack needs to start with room to spare for the rest,
// and what must still be free once it runs (WiFi, the web interface and the
// screen need it; below that the device runs out of memory). If less is left,
// Bluetooth goes off again by itself.
constexpr size_t kStackRam = 60 * 1024, kKeepFree = 40 * 1024;
size_t heapBefore = 0, stackCost = 0;
const char* noMemory() { return T("Not enough memory for Bluetooth: turn WiFi or Web UI off"); }

// The name ends in "_" and four hex digits like a Meshtastic node, which the
// Meshtastic apps look for.
bool stack() {
    if (stackUp) return true;
    if (sys::freeHeap() < kStackRam) {
        stackError = noMemory();
        return false;
    }
    heapBefore = sys::freeHeap();
    snprintf(deviceName, sizeof(deviceName), "HamOS_%04x", (unsigned)(ESP.getEfuseMac() >> 32 & 0xFFFF));
    NimBLEDevice::init(deviceName);
    if (!NimBLEDevice::getInitialized()) {
        stackError = T("Bluetooth did not start");
        return false;
    }
    NimBLEDevice::setMTU(512);
    // Phones bond with the node: allowed without a PIN ("just works"; the
    // Cardputer shows no pairing dialog).
    NimBLEDevice::setSecurityAuth(true, false, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
    stackError.clear();
    stackUp = true;
    return true;
}

void onNotify(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) {
    int r = cat::ic705::handshakeReply(d, n);
    if (r == 0x64) { granted = true; return; }
    if (r == 0x63 && n >= 6) { pairReply = d[4]; return; }
    if (r) return;
    std::lock_guard<std::mutex> lock(mtx);
    for (size_t i = 0; i < n; i++) rx.push_back(d[i]);
    while (rx.size() > 2048) rx.pop_front();
}

class Callbacks : public NimBLEClientCallbacks {
    void onConnect(NimBLEClient*) override {}
    void onDisconnect(NimBLEClient*) override {
        disconnected = true;
        granted = false;
    }
};
Callbacks callbacks;

void write(const std::vector<uint8_t>& v) {
    if (chr) chr->writeValue(v.data(), v.size(), false);
}

// Looks for the radio, connects, says hello; then waits while it stays connected.
void run(void*) {
    NimBLEUUID service(cat::ic705::kService), characteristic(cat::ic705::kChar);
    while (wanted) {
        if (state == Link::Ready && !disconnected) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        chr = nullptr;
        if (client) {
            if (client->isConnected()) client->disconnect();
        } else {
            client = NimBLEDevice::createClient();
            client->setClientCallbacks(&callbacks, false);
        }
        disconnected = false;
        granted = false;
        pairReply = -1;
        state = Link::Searching;
        statusText = T("Looking for the IC-705...");
        NimBLEScan* scan = NimBLEDevice::getScan();
        scan->setActiveScan(true);
        NimBLEScanResults found = scan->start(5, false);
        NimBLEAddress radio;
        bool seen = false;
        for (int i = 0; i < found.getCount() && !seen; i++) {
            NimBLEAdvertisedDevice d = found.getDevice(i);
            if (d.haveServiceUUID() && d.isAdvertisingService(service)) {
                radio = d.getAddress();
                seen = true;
            }
        }
        scan->clearResults();
        if (!seen) {
            statusText = T("IC-705 not found: Bluetooth on?");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        state = Link::Connecting;
        statusText = T("Connecting to the IC-705...");
        if (!client->connect(radio)) {
            statusText = T("IC-705 did not accept the connection");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        uint16_t mtu = client->getMTU();
        chunk = mtu > 23 ? mtu - 3 : 20;
        NimBLERemoteService* svc = client->getService(service);
        NimBLERemoteCharacteristic* c = svc ? svc->getCharacteristic(characteristic) : nullptr;
        if (!c) {
            client->disconnect();
            statusText = T("IC-705 serial service missing");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (c->canNotify()) c->subscribe(true, onNotify);
        chr = c;
        state = Link::Pairing;
        statusText = T("Pairing: on the radio allow HamOS");
        uint64_t mac = ESP.getEfuseMac();
        write(cat::ic705::sendId(cat::ic705::deviceId(mac)));
        vTaskDelay(pdMS_TO_TICKS(50));
        write(cat::ic705::sendName("HamOS-Cardputer"));
        vTaskDelay(pdMS_TO_TICKS(50));
        write(cat::ic705::sendToken());
        for (int i = 0; i < 300 && !granted && !disconnected; i++) vTaskDelay(pdMS_TO_TICKS(100));   // up to 30 s to accept
        if (granted) {
            state = Link::Ready;
            statusText = T("IC-705 connected");
        } else {
            statusText = T("IC-705: open Bluetooth > Pairing Reception on the radio");
            chr = nullptr;
            client->disconnect();
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
    }
    if (client && client->isConnected()) client->disconnect();
    chr = nullptr;
    state = Link::Off;
    statusText.clear();
    task = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

void ic705Start() {
    if (wanted) return;
    if (!stack()) {
        statusText = stackError;
        return;
    }
    wanted = true;
    if (!task) xTaskCreatePinnedToCore(run, "ic705", 6144, nullptr, 1, &task, 0);
    stackCost = heapBefore > sys::freeHeap() ? heapBefore - sys::freeHeap() : 0;
}

void ic705Stop() { wanted = false; }
Link ic705State() { return state; }
std::string ic705Status() { return statusText; }

bool ic705Write(const uint8_t* d, size_t n) {
    if (state != Link::Ready || !chr) return false;
    for (size_t off = 0; off < n; off += chunk) {
        size_t len = n - off < chunk ? n - off : chunk;
        chr->writeValue(d + off, len, false);
    }
    return true;
}

size_t ic705Read(uint8_t* buf, size_t max) {
    size_t n = 0;
    std::lock_guard<std::mutex> lock(mtx);
    while (n < max && !rx.empty()) {
        buf[n++] = rx.front();
        rx.pop_front();
    }
    return n;
}


// ---- Meshtastic phone API service ----
namespace {

const char* kMeshService = "6ba1b218-15a8-461f-9fa8-5dcae273eafd";
const char* kToRadio = "f75c76d2-129e-4dad-a1dd-7866124401e7";
const char* kFromRadio = "2c55e69e-4993-11ed-b878-0242ac120002";
const char* kFromNum = "ed9da18b-a800-4f66-a670-aa48a4fc4ea5";

bool meshUp = false;
volatile bool appConnected = false, appLeft = false;
NimBLEServer* server = nullptr;
NimBLECharacteristic* fromNumChar = nullptr;
std::deque<std::string> toDevice, toApp;        // guarded by mtx
uint32_t notifiedNum = 0;
volatile uint32_t appReads = 0;                 // replies the app has read since it connected
constexpr size_t kToAppMax = 24;                // handed over as the app reads, never dropped

class ServerCb : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer*) override { appConnected = true; }
    void onDisconnect(NimBLEServer*) override {
        appConnected = false;
        appLeft = true;
    }
};
class ToRadioCb : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* c) override {
        NimBLEAttValue v = c->getValue();
        std::string m((const char*)v.data(), v.length());
        std::lock_guard<std::mutex> lock(mtx);
        if (toDevice.size() < 32) toDevice.push_back(m);
    }
};
class FromRadioCb : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic* c) override {
        std::string v;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (!toApp.empty()) {
                v = toApp.front();
                toApp.pop_front();
                appReads = appReads + 1;
            }
        }
        c->setValue((const uint8_t*)v.data(), v.size());
    }
};
ServerCb serverCb;
ToRadioCb toRadioCb;
FromRadioCb fromRadioCb;

// Advertising, set out by hand so that it fits: the Meshtastic service in the
// advertisement itself (the phone apps scan for exactly that UUID) and the
// name in the scan response.
void advertise() {
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    NimBLEAdvertisementData data;
    data.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
    data.setCompleteServices(NimBLEUUID(kMeshService));
    adv->setAdvertisementData(data);
    NimBLEAdvertisementData scan;
    scan.setName(deviceName);
    adv->setScanResponseData(scan);
    adv->setScanResponse(true);
    adv->setMinPreferred(0x06);     // helps phones connect
    adv->setMaxPreferred(0x12);
    NimBLEDevice::startAdvertising();
}

// Nothing uses Bluetooth any more: stop the stack and give its RAM back.
void releaseIfIdle() {
    if (!stackUp || meshUp || wanted || task) return;
    NimBLEDevice::deinit(true);         // also deletes the server and the client
    server = nullptr;
    fromNumChar = nullptr;
    client = nullptr;
    chr = nullptr;
    stackUp = false;
}

}  // namespace

void meshStart() {
    if (meshUp) return;
    if (!stack()) return;
    if (server) {                   // started before and stopped: only advertise again
        advertise();
        meshUp = true;
        return;
    }
    server = NimBLEDevice::createServer();
    server->setCallbacks(&serverCb);
    server->advertiseOnDisconnect(false);       // tick() decides (not after meshStop)
    NimBLEService* svc = server->createService(kMeshService);
    NimBLECharacteristic* to = svc->createCharacteristic(kToRadio, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
    to->setCallbacks(&toRadioCb);
    NimBLECharacteristic* from = svc->createCharacteristic(kFromRadio, NIMBLE_PROPERTY::READ);
    from->setCallbacks(&fromRadioCb);
    fromNumChar = svc->createCharacteristic(kFromNum, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    uint32_t zero = 0;
    fromNumChar->setValue(zero);
    svc->start();
    advertise();
    meshUp = true;
    stackCost = heapBefore > sys::freeHeap() ? heapBefore - sys::freeHeap() : 0;
    if (sys::freeHeap() < kKeepFree) {      // it fits, but leaves too little: off again
        meshStop();
        stackError = noMemory();
    }
}

void meshStop() {
    if (!meshUp) return;
    NimBLEDevice::stopAdvertising();
    if (server)
        for (uint16_t id : server->getPeerDevices()) server->disconnect(id);
    meshUp = false;
    appConnected = false;
    phoneapi::reset();
    {
        std::lock_guard<std::mutex> lock(mtx);
        toDevice.clear();
        toApp.clear();
    }
    releaseIfIdle();
}

bool meshConnected() { return meshUp && appConnected; }
bool meshAdvertising() { return meshUp && !appConnected; }
std::string meshName() { return deviceName; }
std::string meshStatus() { return stackError; }
size_t ramUsed() { return stackUp ? stackCost : 0; }
uint32_t appRead() { return appReads; }

void tick() {
    if (!meshUp) {
        releaseIfIdle();            // the IC-705 link has ended too
        return;
    }
    if (appLeft) {
        appLeft = false;
        appReads = 0;
        phoneapi::reset();
        {
            std::lock_guard<std::mutex> lock(mtx);
            toDevice.clear();
            toApp.clear();
        }
        NimBLEDevice::startAdvertising();       // ready for the next connection
    }
    for (;;) {
        std::string m;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (toDevice.empty()) break;
            m = toDevice.front();
            toDevice.pop_front();
        }
        phoneapi::handleToRadio(m);
    }
    phoneapi::tick();
    // Replies go over as the app reads them (a long node list waits in
    // phoneapi, nothing is dropped). The app reads until it gets an empty
    // answer, then waits for a FromNum notification: one goes out whenever
    // new replies are handed over, also the rest of a long list.
    bool handed = false;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (toApp.size() >= kToAppMax) break;
        }
        std::string f;
        if (!phoneapi::nextFromRadio(f)) break;
        std::lock_guard<std::mutex> lock(mtx);
        toApp.push_back(std::move(f));
        handed = true;
    }
    uint32_t num = phoneapi::fromNum();
    if ((handed || num != notifiedNum) && appConnected && fromNumChar) {
        notifiedNum = num;
        fromNumChar->setValue(num);
        fromNumChar->notify();
    }
}

}  // namespace ble
#endif
