// Build gate for the BLE migration: proves NimBLE-Arduino 2.x compiles and
// links against the current espressif32 core on seeed_xiao_esp32s3 before
// the transport code depends on it. Built with `pio run -e nimble_gate`.
#include <Arduino.h>
#include <NimBLEDevice.h>

static const char kServiceUuid[] = "CF6CFB03-E882-4440-B6EA-A5A58B3D6363";
static const char kReqUuid[]     = "E05F9EA2-DA51-4E06-91DF-BD829E3CD62B";
static const char kRespUuid[]    = "6B4821BA-0660-4685-8754-58209AA8B0D5";
static const char kInfoUuid[]    = "7D0F0CCA-EF5C-4C18-B88E-14DA94063ABB";

class GateServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *server, NimBLEConnInfo &info) override {
        // Active connection params used while a request is in flight.
        server->updateConnParams(info.getConnHandle(), 15, 30, 0, 6000);
    }

    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &info, int reason) override {
        (void)server;
        (void)info;
        (void)reason;
    }
};

class GateReqCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *ch, NimBLEConnInfo &info) override {
        (void)ch;
        (void)info;
    }
};

void setup() {
    Serial.begin(115200);

    NimBLEDevice::init("ti84-ble-gate");

    NimBLEServer *server = NimBLEDevice::createServer();
    server->setCallbacks(new GateServerCallbacks());

    NimBLEService *svc = server->createService(kServiceUuid);

    NimBLECharacteristic *req = svc->createCharacteristic(kReqUuid, NIMBLE_PROPERTY::NOTIFY);
    req->setCallbacks(new GateReqCallbacks());
    svc->createCharacteristic(kRespUuid, NIMBLE_PROPERTY::WRITE);
    svc->createCharacteristic(kInfoUuid, NIMBLE_PROPERTY::READ);

    server->start();

    NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
    adv->addServiceUUID(NimBLEUUID(kServiceUuid));
    // 20 ms fast-advertising window (32 * 0.625 ms).
    adv->setMinInterval(32);
    adv->setMaxInterval(32);
    NimBLEDevice::startAdvertising();

    Serial.printf("gate: NimBLE up, mtu=%u\n", (unsigned)NimBLEDevice::getMTU());
}

void loop() {
    delay(1000);
}