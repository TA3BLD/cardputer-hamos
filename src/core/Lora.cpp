#include "Lora.h"
#include <M5Cardputer.h>
#include <RadioLib.h>
#include <SPI.h>
#include <cstdlib>
#include <cstring>
#include "Cap.h"
#include "Config.h"
#include "Keyer.h"
#include "Lang.h"

namespace lora {

static Module* module = nullptr;
static SX1262* radio = nullptr;
static bool isReady = false, transmitting = false;
static std::string lastError = "not started";
static RxHandler handler = nullptr;
static volatile bool irq = false;
static uint32_t txStartMs = 0;

static void IRAM_ATTR onDio1() { irq = true; }

// Is the cap's SX1262 there? A reset, then its version text ("SX1261 ...")
// read over SPI, tried until `budgetMs` runs out. Without the cap RadioLib's
// own search waits about 10 s (10 tries of up to 1 s), so it only runs once
// the chip has answered here. The cap is plugged in some days and not others.
static bool chipAnswers(uint32_t budgetMs) {
#ifdef HAMOS_SIM
    (void)budgetMs;
    return true;
#else
    pinMode(cap::LORA_CS, OUTPUT);
    digitalWrite(cap::LORA_CS, HIGH);
    pinMode(cap::LORA_BUSY, INPUT);
    pinMode(cap::LORA_RST, OUTPUT);
    uint32_t start = millis();
    while (millis() - start < budgetMs) {
        digitalWrite(cap::LORA_RST, LOW);
        delay(2);
        digitalWrite(cap::LORA_RST, HIGH);
        uint32_t t = millis();          // a present chip is ready (BUSY low) within a few ms
        while (digitalRead(cap::LORA_BUSY) == HIGH && millis() - t < 50) delay(1);
        char version[17] = {0};
        SPI.beginTransaction(SPISettings(2000000, MSBFIRST, SPI_MODE0));
        digitalWrite(cap::LORA_CS, LOW);
        SPI.transfer(0x1D);             // read register 0x0320 (the version text): command, address, status
        SPI.transfer(0x03);
        SPI.transfer(0x20);
        SPI.transfer(0x00);
        for (int i = 0; i < 16; i++) version[i] = (char)SPI.transfer(0x00);
        digitalWrite(cap::LORA_CS, HIGH);
        SPI.endTransaction();
        if (strncmp(version, "SX126", 5) == 0) return true;
        delay(100);
    }
    return false;
#endif
}
static bool capChecked = false, capFound = false;

bool begin(const Settings& s) {
    isReady = transmitting = false;
    if (keyer::paddleUsesCapPins()) {   // no cap: the paddle has its pins
        lastError = "LoRa pins used by the paddle";
        return false;
    }
    // Looked for once per start, at most 3 s: plug the cap in, then switch on.
    if (!capChecked) {
        capFound = chipAnswers(3000);
        capChecked = true;
    }
    if (!capFound) {
        lastError = T("No LoRa cap found (attach it and restart)");
        return false;
    }
    if (!radio) {
        module = new Module(cap::LORA_CS, cap::LORA_DIO1, cap::LORA_RST, cap::LORA_BUSY, SPI);
        radio = new SX1262(module);
    }
    // The cap's SX1262 module has a 1.8 V TCXO on DIO3. If the chip does not
    // start with it, fall back to a plain crystal (the same thing the
    // Meshtastic firmware does). "lora_tcxo" in config.txt overrides this.
    float tcxo = (float)atof(config::get("lora_tcxo", "1.8").c_str());
    int16_t err = radio->begin(s.freqMhz, s.bwKhz, s.sf, s.cr, s.syncWord, s.powerDbm, s.preamble, tcxo, false);
    if (err != RADIOLIB_ERR_NONE && tcxo != 0)
        err = radio->begin(s.freqMhz, s.bwKhz, s.sf, s.cr, s.syncWord, s.powerDbm, s.preamble, 0, false);
    if (err != RADIOLIB_ERR_NONE) {
        lastError = "LoRa radio not found (error " + std::to_string(err) + ")";
        return false;
    }
    radio->setDio2AsRfSwitch(true);
    radio->setCurrentLimit(140);
    radio->setRxBoostedGainMode(true);
    radio->setCRC(2);
    radio->setDio1Action(onDio1);
    irq = false;
    err = radio->startReceive();
    if (err != RADIOLIB_ERR_NONE) {
        lastError = "LoRa receive failed (error " + std::to_string(err) + ")";
        return false;
    }
    lastError.clear();
    isReady = true;
    return true;
}

bool ready() { return isReady; }
std::string error() { return lastError; }
void onReceive(RxHandler h) { handler = h; }
bool busy() { return transmitting; }

bool send(const uint8_t* data, size_t len) {
    if (!isReady || transmitting || len == 0 || len > 255) return false;
    irq = false;
    if (radio->startTransmit(data, len) != RADIOLIB_ERR_NONE) {
        radio->startReceive();
        return false;
    }
    transmitting = true;
    txStartMs = millis();
    return true;
}

void tick() {
    if (!isReady) return;
    if (transmitting && millis() - txStartMs > 15000) irq = true;   // never get stuck in transmit
    if (!irq) return;
    irq = false;
    if (transmitting) {
        radio->finishTransmit();
        transmitting = false;
    } else {
        uint8_t buf[256];
        size_t len = radio->getPacketLength();
        if (len > 0 && len <= 255 && radio->readData(buf, len) == RADIOLIB_ERR_NONE && handler)
            handler(buf, len, radio->getRSSI(), radio->getSNR());
    }
    radio->startReceive();
}

}  // namespace lora
