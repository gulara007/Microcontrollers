// ============================================================================
// Lab 8b — Board A: the NODE, radio locked (pairing + authenticated write)
// arduino-esp32 core 3.3.12 (Bluedroid classic BLE). Board: ESP32S3 Dev Module.
//
// Changes vs Lab 7 node:
//   * String instead of std::string (core 3.x API)
//   * LE Secure Connections pairing, bonding, MITM
//   * random passkey, regenerated every pairing (no static passkey trap)
//   * passkey is shown on the STM32 console (frame 0x14), the node is DisplayOnly
//   * Sample interval + Ack need an authenticated (level 4) write
//
// Run A1-A5 against this: A1 read works, A2/A3 writes are refused (0x05),
// A4/A5 still work.
// ============================================================================
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include <BLESecurity.h>

#define RX_PIN 18
#define TX_PIN 17
#define NODE_NAME "NODE-07"

#define UUID_SOIL     "5ed9f337-eae9-4897-b6ff-b84ac2c74462"
#define UUID_CTRL_SVC "e9f85c90-b640-404b-b55d-9cc28574de4f"
#define UUID_INTERVAL "6f713e98-229e-48ba-80d4-2e0a8dff5322"
#define UUID_ACK      "289bb2cf-7f13-45ff-9825-ce4fbd6346c7"
#define UUID_RECORD   "8d1cfbc0-982f-427c-a099-6af6f017babb"

#define MSG_READING         0x01
#define MSG_RESEND          0x02
#define MSG_INTERVAL_REPORT 0x03
#define MSG_A_ACK           0x11
#define MSG_A_SET_INTERVAL  0x12
#define MSG_A_LINK          0x13
#define MSG_A_PASSKEY       0x14          // A -> STM32: u32 passkey to display

BLEServer *srv;
BLEAdvertising *adv;
BLECharacteristic *tempChr, *humChr, *soilChr, *battChr, *intChr, *ackChr, *recChr;

volatile bool connected = false;
volatile bool linkChanged = false;
volatile bool ackPending = false, intPending = false;
volatile uint16_t ackVal = 0, intVal = 0;

bool stm32Seen = false;
uint16_t dummySeq = 60000;
uint32_t lastDummy = 0;

// true only after a real passkey pairing happened in this connection.
// The attacker uses Just Works (no passkey) -> stays false -> writes rejected.
volatile bool sessionPaired = false;

// ---------------- frame: AA type len payload chk ----------------
void sendFrame(uint8_t type, const uint8_t *p, uint8_t len) {
  uint8_t chk = type ^ len;
  Serial1.write(0xAA); Serial1.write(type); Serial1.write(len);
  for (uint8_t i = 0; i < len; i++) { Serial1.write(p[i]); chk ^= p[i]; }
  Serial1.write(chk);
}

struct Decoder {
  uint8_t st = 0, type = 0, len = 0, idx = 0, chk = 0, buf[16];
  bool feed(uint8_t b) {
    switch (st) {
      case 0: if (b == 0xAA) st = 1; break;
      case 1: type = b; chk = b; st = 2; break;
      case 2: len = b; chk ^= b; idx = 0;
              if (len > sizeof(buf)) st = 0; else st = len ? 3 : 4; break;
      case 3: buf[idx++] = b; chk ^= b; if (idx == len) st = 4; break;
      case 4: st = 0; return b == chk;
    }
    return false;
  }
} dec;

// ---------------- security: show the passkey on the STM32 console ----------
// Only onPassKeyNotify is overridden; the other callbacks keep their defaults.
class SecurityCallbacks : public BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 0; }     // node does not type
  void onPassKeyNotify(uint32_t key) override {          // node 'displays' it
    sessionPaired = true;                                // a real passkey pairing is happening
    uint8_t v[4] = { (uint8_t)key, (uint8_t)(key >> 8),
                     (uint8_t)(key >> 16), (uint8_t)(key >> 24) };
    sendFrame(MSG_A_PASSKEY, v, 4);                       // STM32 prints it
    Serial.printf("PASSKEY to display: %06u\n", key);
  }
  bool onSecurityRequest() override { return true; }
  bool onConfirmPIN(uint32_t pin) override { return true; }
};

// ---------------- GATT callbacks ----------------
class NodeCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *s) override { connected = true; linkChanged = true; sessionPaired = false; }
  void onDisconnect(BLEServer *s) override {
    connected = false; linkChanged = true; sessionPaired = false;
    BLECharacteristic *n[] = { tempChr, humChr, soilChr, battChr, intChr, recChr };
    for (auto c : n) ((BLE2902 *)c->getDescriptorByUUID((uint16_t)0x2902))->setNotifications(false);
    s->startAdvertising();
  }
};

class ControlCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    if (!sessionPaired) {                                // reject unauthenticated writes (A2/A3)
      Serial.println("WRITE REJECTED: not authenticated (no passkey pairing)");
      return;
    }
    String v = c->getValue();                            // core 3.x: String
    if (v.length() < 2) return;
    uint16_t x = (uint8_t)v[0] | ((uint8_t)v[1] << 8);
    if (c == ackChr) { ackVal = x; ackPending = true; }
    else if (c == intChr) { intVal = x; intPending = true; }
  }
};

BLECharacteristic *notifyChr(BLEService *s, BLEUUID u) {
  BLECharacteristic *c = s->createCharacteristic(u,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  c->addDescriptor(new BLE2902());
  return c;
}

void setU16(BLECharacteristic *c, uint16_t x) {
  uint8_t v[2] = { (uint8_t)(x & 0xFF), (uint8_t)(x >> 8) };
  c->setValue(v, 2);
}

// p = seq(2) temp(2) hum(2) soil(2) batt(1); Record = 9 bytes + flags(1)
void applyReading(const uint8_t *p, bool live) {
  uint8_t rec[10];
  memcpy(rec, p, 9);
  rec[9] = live ? 0x00 : 0x01;
  recChr->setValue(rec, 10);
  if (live) {
    tempChr->setValue((uint8_t *)p + 2, 2);
    humChr->setValue((uint8_t *)p + 4, 2);
    soilChr->setValue((uint8_t *)p + 6, 2);
    battChr->setValue((uint8_t *)p + 8, 1);
  }
  if (connected) {
    if (live) { tempChr->notify(); humChr->notify(); soilChr->notify(); battChr->notify(); }
    recChr->notify();
  }
}

void printHandles() {
  Serial.println("---- GATT handles on the server ----");
  struct { const char *n; BLECharacteristic *c; } t[] = {
    {"Temperature 0x2A6E", tempChr}, {"Humidity 0x2A6F", humChr}, {"Soil (custom)", soilChr},
    {"Battery 0x2A19", battChr}, {"Sample interval", intChr}, {"Ack up to", ackChr}, {"Record", recChr} };
  for (auto &e : t) {
    BLEDescriptor *d = e.c->getDescriptorByUUID((uint16_t)0x2902);
    Serial.printf("%-20s value 0x%04X", e.n, e.c->getHandle());
    if (d) Serial.printf("  CCCD 0x%04X", d->getHandle());
    Serial.println();
  }
}

void setup() {
  Serial.begin(115200);
  Serial1.setRxBufferSize(1024);
  Serial1.begin(115200, SERIAL_8N1, RX_PIN, TX_PIN);

  BLEDevice::init(NODE_NAME);

  // ---- security: Secure Connections, bonding, MITM, random passkey ----
  BLEDevice::setSecurityCallbacks(new SecurityCallbacks());
  BLESecurity *sec = new BLESecurity();
  sec->setCapability(ESP_IO_CAP_OUT);                    // DisplayOnly
  // (bonding, MITM, SC). bonding = false so every connection needs a fresh
  // passkey (avoids iOS caching the bond and skipping the passkey). For the
  // Cost section (bonded reconnection) set the first argument back to true.
  sec->setAuthenticationMode(false, true, true);
  sec->setPassKey(false, 0);                             // random passkey, not fixed
  sec->regenPassKeyOnConnect(true);                      // new one every pairing
  sec->setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  sec->setRespEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);

  srv = BLEDevice::createServer();
  srv->setCallbacks(new NodeCallbacks());

  BLEService *ess = srv->createService(BLEUUID((uint16_t)0x181A));
  tempChr = notifyChr(ess, BLEUUID((uint16_t)0x2A6E));
  humChr  = notifyChr(ess, BLEUUID((uint16_t)0x2A6F));
  soilChr = notifyChr(ess, BLEUUID(UUID_SOIL));

  BLEService *bas = srv->createService(BLEUUID((uint16_t)0x180F));
  battChr = notifyChr(bas, BLEUUID((uint16_t)0x2A19));

  BLEService *ctl = srv->createService(BLEUUID(UUID_CTRL_SVC));
  intChr = ctl->createCharacteristic(BLEUUID(UUID_INTERVAL),
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE |
      BLECharacteristic::PROPERTY_NOTIFY);
  intChr->addDescriptor(new BLE2902());
  intChr->setAccessPermissions(ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE_ENC_MITM); // level 4 write
  ackChr = ctl->createCharacteristic(BLEUUID(UUID_ACK),
      BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  ackChr->setAccessPermissions(ESP_GATT_PERM_WRITE_ENC_MITM);
  recChr = notifyChr(ctl, BLEUUID(UUID_RECORD));
  ControlCallbacks *cb = new ControlCallbacks();
  intChr->setCallbacks(cb);
  ackChr->setCallbacks(cb);

  uint8_t p[9] = { 0, 0, 0x59, 0x08, 0xD4, 0x12, 0xF4, 0x01, 87 };
  setU16(intChr, 1);
  ess->start(); bas->start(); ctl->start();

  adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(BLEUUID((uint16_t)0x181A));
  adv->setMinInterval(160);
  adv->setMaxInterval(160);
  BLEAdvertisementData sr; sr.setName(NODE_NAME);
  adv->setScanResponseData(sr);
  applyReading(p, true);
  BLEDevice::startAdvertising();

  Serial.printf("Node up (8b, radio locked). MAC %s\n", BLEDevice::getAddress().toString().c_str());
  printHandles();
}

void loop() {
  while (Serial1.available()) {
    if (!dec.feed(Serial1.read())) continue;
    stm32Seen = true;
    if ((dec.type == MSG_READING || dec.type == MSG_RESEND) && dec.len == 9)
      applyReading(dec.buf, dec.type == MSG_READING);
    else if (dec.type == MSG_INTERVAL_REPORT && dec.len == 2) {
      intChr->setValue(dec.buf, 2);
      if (connected) intChr->notify();
    }
  }

  if (linkChanged) {
    linkChanged = false;
    uint8_t up = connected;
    sendFrame(MSG_A_LINK, &up, 1);
    Serial.printf("[%lu ms] link %s\n", millis(), up ? "UP" : "DOWN -> advertising");
  }
  if (ackPending) {
    ackPending = false;
    uint8_t v[2] = { (uint8_t)(ackVal & 0xFF), (uint8_t)(ackVal >> 8) };
    sendFrame(MSG_A_ACK, v, 2);
  }
  if (intPending) {
    intPending = false;
    uint8_t v[2] = { (uint8_t)(intVal & 0xFF), (uint8_t)(intVal >> 8) };
    sendFrame(MSG_A_SET_INTERVAL, v, 2);
    Serial.printf("sample interval written: %u s\n", intVal);
  }

  if (!stm32Seen && connected && millis() - lastDummy >= 1000) {
    lastDummy = millis();
    int16_t t = 2137;
    uint8_t p[9] = { (uint8_t)(dummySeq & 0xFF), (uint8_t)(dummySeq >> 8),
                     (uint8_t)(t & 0xFF), (uint8_t)(t >> 8), 0xD4, 0x12, 0xF4, 0x01, 87 };
    dummySeq++;
    applyReading(p, true);
  }
}
