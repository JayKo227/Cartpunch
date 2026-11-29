// =====================================================================
// CartPunch smart cart firmware — ESP32 DevKit V1 (ESP32-WROOM-32)
//
// Hardware (Cart01 prototype):
//   Nextion NX8048P070-011C  Serial2  Nextion TX -> D16 (RX2), Nextion RX -> D17 (TX2), 115200
//   GM65 barcode scanner      Serial1  GM65 TX -> D26 (RX),    GM65 RX -> D27 (TX),    9600
//   Battery sense             D34 via 100k/100k divider from B+ (pin sees half the battery voltage)
//   Battery                   2x 18650 in parallel (1S, 3.0-4.2 V), TP4056 + boost to 5 V
//
// Besides scanning, the cart reports its health to Firebase every 30 s at
//   carts/<CART_ID>/status = { battery, batteryVoltage, wifiRssi, scanner, display,
//                              lastSeen, uptimeSec, firmware, ip }
// The admin dashboard shows a cart as Offline when lastSeen is older than 90 s.
//
// Libraries: ESP32 board package (Espressif) and "Firebase Arduino Client Library for
// ESP8266 and ESP32" by Mobizt (Firebase_ESP_Client.h).
// =====================================================================

#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include "addons/TokenHelper.h"
#include "addons/RTDBHelper.h"
#include <vector>

// ---------------------------------------------------------------------
// 1. SETTINGS — change these per cart
// ---------------------------------------------------------------------
#define CART_ID           "Cart01"
#define FIRMWARE_VERSION  "1.0.0"

#define WIFI_SSID         "YOUR_WIFI_NAME"
#define WIFI_PASSWORD     "YOUR_WIFI_PASSWORD"

#define API_KEY           "AIzaSyAnpeLs7fpfkWIxdlqttvd9N_kQM1fss0E"
#define DATABASE_URL      "cartpunch-a2267-default-rtdb.asia-southeast1.firebasedatabase.app"

// Pins
#define NEXTION_RX_PIN    16      // ESP32 RX2 <- Nextion TX
#define NEXTION_TX_PIN    17      // ESP32 TX2 -> Nextion RX
#define NEXTION_BAUD      115200
#define SCANNER_RX_PIN    26      // ESP32 RX  <- GM65 TX
#define SCANNER_TX_PIN    27      // ESP32 TX  -> GM65 RX
#define SCANNER_BAUD      9600
#define BATTERY_PIN       34      // ADC1, input only
#define BATTERY_DIVIDER   2.0f    // 100k/100k -> pin sees half

// Timing
#define STATUS_INTERVAL_MS   30000UL  // send status to Firebase
#define PROBE_INTERVAL_MS    15000UL  // ask the scanner and display "are you there?"
#define DEVICE_TIMEOUT_MS    40000UL  // no answer for this long -> "error"
#define WIFI_RETRY_MS        10000UL

HardwareSerial &Nextion = Serial2;
HardwareSerial &Scanner = Serial1;

FirebaseData fbdo;
FirebaseData statusFbdo;   // separate object so status writes never disturb scan lookups
FirebaseAuth auth;
FirebaseConfig config;

// ---------------------------------------------------------------------
// 2. CART SESSION STATE
// ---------------------------------------------------------------------
struct CartItem {
  String barcode;
  String name;
  float price;
  int quantity;
};

std::vector<CartItem> activeCart;
float maxBudget = 0.0;
float currentTotal = 0.0;
bool sessionActive = false;

// ---------------------------------------------------------------------
// 3. HEALTH STATE
// ---------------------------------------------------------------------
unsigned long lastScannerReply = 0;   // last time the GM65 answered or sent a barcode
unsigned long lastDisplayReply = 0;   // last time the Nextion sent anything valid
unsigned long lastProbe = 0;
unsigned long lastStatusSent = 0;
unsigned long lastWifiAttempt = 0;
bool lastScannerOk = false;
bool lastDisplayOk = false;
float batteryVoltageSmoothed = -1;

void processUICommand(String cmd);
void lookupAndProcessItem(String barcode);
void updateItemQuantity(String barcode, int newQty);
void recalculateCartTotals();
void saveTransactionToLedger();
void sendToDisplay(String cmd);

// ---------------------------------------------------------------------
// SETUP
// ---------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Nextion.begin(NEXTION_BAUD, SERIAL_8N1, NEXTION_RX_PIN, NEXTION_TX_PIN);
  Scanner.begin(SCANNER_BAUD, SERIAL_8N1, SCANNER_RX_PIN, SCANNER_TX_PIN);

  analogReadResolution(12);
  analogSetPinAttenuation(BATTERY_PIN, ADC_11db);   // allows up to ~3.1 V on the pin

  Serial.printf("\nCartPunch %s firmware %s\n", CART_ID, FIRMWARE_VERSION);

  // Wi-Fi: try for 15 s, then keep going; loop() keeps retrying so the cart still boots offline.
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println(WiFi.status() == WL_CONNECTED ? "\nWi-Fi connected: " + WiFi.localIP().toString()
                                               : "\nWi-Fi not connected yet, will keep retrying");

  // Firebase without a user sign-in: the database rules allow carts to write their own status,
  // read products, and save transactions.
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  config.signer.test_mode = true;
  config.token_status_callback = tokenStatusCallback;
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);

  probeDevices();
}

// ---------------------------------------------------------------------
// LOOP
// ---------------------------------------------------------------------
void loop() {
  readNextion();
  readScanner();

  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED && now - lastWifiAttempt > WIFI_RETRY_MS) {
    lastWifiAttempt = now;
    Serial.println("Wi-Fi lost, reconnecting...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }

  if (now - lastProbe > PROBE_INTERVAL_MS) {
    probeDevices();
  }

  // Send status every 30 s, or straight away when the scanner or display changes state.
  bool scannerOk = isScannerOk();
  bool displayOk = isDisplayOk();
  bool changed = (scannerOk != lastScannerOk) || (displayOk != lastDisplayOk);
  if ((now - lastStatusSent > STATUS_INTERVAL_MS) || (changed && now - lastStatusSent > 5000) || lastStatusSent == 0) {
    if (sendStatus(scannerOk, displayOk)) {
      lastScannerOk = scannerOk;
      lastDisplayOk = displayOk;
    }
  }
}

// ---------------------------------------------------------------------
// HEALTH CHECKS
// ---------------------------------------------------------------------
bool isScannerOk() { return lastScannerReply > 0 && millis() - lastScannerReply < DEVICE_TIMEOUT_MS; }
bool isDisplayOk() { return lastDisplayReply > 0 && millis() - lastDisplayReply < DEVICE_TIMEOUT_MS; }

void probeDevices() {
  lastProbe = millis();

  // Nextion: "sendme" makes it answer 0x66 <page> FF FF FF.
  Nextion.print("sendme");
  Nextion.write(0xFF); Nextion.write(0xFF); Nextion.write(0xFF);

  // GM65: read one byte of its settings (zone 0x000A). It answers 02 00 00 01 <value> <crc>.
  // CRC bytes AB CD tell the GM65 not to check the CRC.
  const uint8_t query[] = {0x7E, 0x00, 0x07, 0x01, 0x00, 0x0A, 0x01, 0xAB, 0xCD};
  Scanner.write(query, sizeof(query));
}

// Battery % from the Li-ion voltage curve (1S, 3.0-4.2 V). Readings run a little high while
// the TP4056 is charging, so the value is a guide, not exact.
int batteryPercent(float v) {
  const float volts[] = {4.20, 4.10, 4.00, 3.90, 3.80, 3.70, 3.60, 3.50, 3.40, 3.30, 3.00};
  const int pct[]     = {100,  90,   79,   68,   56,   42,   25,   14,   7,    3,    0};
  if (v >= volts[0]) return 100;
  for (int i = 1; i < 11; i++) {
    if (v >= volts[i]) {
      float t = (v - volts[i]) / (volts[i - 1] - volts[i]);
      return (int)(pct[i] + t * (pct[i - 1] - pct[i]) + 0.5f);
    }
  }
  return 0;
}

float readBatteryVoltage() {
  uint32_t total = 0;
  for (int i = 0; i < 16; i++) {
    total += analogReadMilliVolts(BATTERY_PIN);   // factory-calibrated reading
    delay(2);
  }
  float v = (total / 16.0f) / 1000.0f * BATTERY_DIVIDER;
  batteryVoltageSmoothed = batteryVoltageSmoothed < 0 ? v : batteryVoltageSmoothed * 0.7f + v * 0.3f;
  return batteryVoltageSmoothed;
}

bool sendStatus(bool scannerOk, bool displayOk) {
  lastStatusSent = millis();   // also when offline, so we don't retry every loop
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return false;

  float volts = readBatteryVoltage();
  FirebaseJson json;
  json.set("battery", batteryPercent(volts));
  json.set("batteryVoltage", roundf(volts * 100) / 100.0);
  json.set("wifiRssi", WiFi.RSSI());
  json.set("scanner", scannerOk ? "ok" : "error");
  json.set("display", displayOk ? "ok" : "error");
  json.set("lastSeen/.sv", "timestamp");          // Firebase server time
  json.set("uptimeSec", (int)(millis() / 1000));
  json.set("firmware", FIRMWARE_VERSION);
  json.set("ip", WiFi.localIP().toString());

  String path = String("/carts/") + CART_ID + "/status";
  if (Firebase.RTDB.setJSON(&statusFbdo, path.c_str(), &json)) {
    Serial.printf("Status sent: battery %d%% (%.2f V), Wi-Fi %d dBm, scanner %s, display %s\n",
                  batteryPercent(volts), volts, WiFi.RSSI(),
                  scannerOk ? "ok" : "ERROR", displayOk ? "ok" : "ERROR");
    return true;
  }
  Serial.println("Status write failed: " + statusFbdo.errorReason());
  return false;
}

// ---------------------------------------------------------------------
// NEXTION (Serial2): binary replies end with FF FF FF; UI commands are text lines ending in \n
// ---------------------------------------------------------------------
String nextionText = "";
int nextionFF = 0;

void readNextion() {
  while (Nextion.available()) {
    uint8_t b = Nextion.read();
    if (b == 0xFF) {
      if (++nextionFF == 3) {             // end of a Nextion frame (reply, touch event, startup)
        nextionFF = 0;
        lastDisplayReply = millis();
        String frame = nextionText;
        nextionText = "";
        frame.trim();
        if (frame.length() > 3 && isTextCommand(frame)) processUICommand(frame);
      }
      continue;
    }
    nextionFF = 0;
    if (b == '\n' || b == '\r') {         // text command sent with prints + printh 0A
      String cmd = nextionText;
      nextionText = "";
      cmd.trim();
      if (cmd.length() > 0 && isTextCommand(cmd)) {
        lastDisplayReply = millis();
        processUICommand(cmd);
      }
    } else if (nextionText.length() < 120) {
      nextionText += (char)b;
    }
  }
}

bool isTextCommand(const String &s) {
  return s.startsWith("SET_BUDGET:") || s.startsWith("UPDATE_QTY:") || s == "CHECKOUT";
}

// ---------------------------------------------------------------------
// GM65 SCANNER (Serial1): barcodes end with \r; settings replies start with 02 00 00
// ---------------------------------------------------------------------
String scanBuffer = "";
int replyPrefix = 0;    // how many bytes of 02 00 00 we have seen
int replySkip = 0;      // remaining reply bytes to drop

void readScanner() {
  while (Scanner.available()) {
    uint8_t b = Scanner.read();

    if (replySkip > 0) { replySkip--; continue; }

    if ((replyPrefix == 0 && b == 0x02) || (replyPrefix > 0 && replyPrefix < 3 && b == 0x00)) {
      if (++replyPrefix == 3) {           // 02 00 00 -> scanner answered the probe
        replyPrefix = 0;
        replySkip = 4;                    // length, value, 2 CRC bytes
        lastScannerReply = millis();
      }
      continue;
    }
    replyPrefix = 0;

    if (b == '\r' || b == '\n') {
      scanBuffer.trim();
      if (scanBuffer.length() > 0) {
        lastScannerReply = millis();      // a real scan also proves the scanner works
        Serial.println("Scanned: " + scanBuffer);
        if (sessionActive) lookupAndProcessItem(scanBuffer);
      }
      scanBuffer = "";
    } else if (b >= 0x20 && b < 0x7F && scanBuffer.length() < 64) {
      scanBuffer += (char)b;
    }
  }
}

// ---------------------------------------------------------------------
// 4. UI COMMANDS FROM THE NEXTION
// ---------------------------------------------------------------------
void processUICommand(String cmd) {
  if (cmd.startsWith("SET_BUDGET:")) {
    maxBudget = cmd.substring(11).toFloat();
    sessionActive = true;
    activeCart.clear();
    currentTotal = 0.0;
    Serial.println("Session Started. Budget: " + String(maxBudget));
  } else if (cmd.startsWith("UPDATE_QTY:")) {
    // Format: UPDATE_QTY:Barcode:NewQuantity (e.g., UPDATE_QTY:48060262:2)
    int firstColon = cmd.indexOf(':', 11);
    String bCode = cmd.substring(11, firstColon);
    int newQty = cmd.substring(firstColon + 1).toInt();
    updateItemQuantity(bCode, newQty);
  } else if (cmd == "CHECKOUT") {
    saveTransactionToLedger();
    sessionActive = false;
  }
}

// ---------------------------------------------------------------------
// 5. PRODUCT LOOKUP, BUDGET AND TOTALS
// ---------------------------------------------------------------------
void lookupAndProcessItem(String barcode) {
  String itemName = "";
  float itemPrice = 0.0;

  if (Firebase.ready()) {
    String path = "/products/" + barcode;
    // Catalog items use item_name/unit_price; items added from the dashboard also have name/price.
    if (Firebase.RTDB.getString(&fbdo, path + "/name")) itemName = fbdo.stringData();
    else if (Firebase.RTDB.getString(&fbdo, path + "/item_name")) itemName = fbdo.stringData();
    if (Firebase.RTDB.getFloat(&fbdo, path + "/price")) itemPrice = fbdo.floatData();
    else if (Firebase.RTDB.getFloat(&fbdo, path + "/unit_price")) itemPrice = fbdo.floatData();
  }

  if (itemName != "") {
    if (currentTotal + itemPrice > maxBudget) {
      sendToDisplay("TRIGGER:LIMIT_REACHED");
      sendToDisplay("VAR:ItemToAdd=" + String(itemPrice));
      sendToDisplay("VAR:NewTotal=" + String(currentTotal + itemPrice));
      Serial.println("BLOCKED: Adding this item exceeds the budget!");
      return;
    }

    bool found = false;
    for (int i = 0; i < activeCart.size(); i++) {
      if (activeCart[i].barcode == barcode) {
        activeCart[i].quantity++;
        found = true;
        break;
      }
    }
    if (!found) {
      activeCart.push_back({barcode, itemName, itemPrice, 1});
    }
    recalculateCartTotals();
  }
}

void updateItemQuantity(String barcode, int newQty) {
  for (int i = 0; i < activeCart.size(); i++) {
    if (activeCart[i].barcode == barcode) {
      float priceDifference = (newQty - activeCart[i].quantity) * activeCart[i].price;
      if (currentTotal + priceDifference > maxBudget) {
        sendToDisplay("TRIGGER:LIMIT_REACHED");
        return;
      }
      activeCart[i].quantity = newQty;
      if (activeCart[i].quantity <= 0) {
        activeCart.erase(activeCart.begin() + i);
      }
      break;
    }
  }
  recalculateCartTotals();
}

void recalculateCartTotals() {
  currentTotal = 0.0;
  for (int i = 0; i < activeCart.size(); i++) {
    currentTotal += (activeCart[i].price * activeCart[i].quantity);
  }
  if (currentTotal >= (maxBudget * 0.70)) {
    sendToDisplay("TRIGGER:WARNING_70_PERCENT");
  }
  sendToDisplay("UI_UPDATE:Total=" + String(currentTotal));
  sendToDisplay("UI_UPDATE:Remaining=" + String(maxBudget - currentTotal));
}

// ---------------------------------------------------------------------
// 6. TRANSACTION LEDGER
// ---------------------------------------------------------------------
void saveTransactionToLedger() {
  if (Firebase.ready()) {
    String sessionID = String(millis());
    String path = "/transactions/txn_" + sessionID;
    Firebase.RTDB.setFloat(&fbdo, path + "/totalSpent", currentTotal);
    Firebase.RTDB.setFloat(&fbdo, path + "/maxBudget", maxBudget);
    for (int i = 0; i < activeCart.size(); i++) {
      Firebase.RTDB.setString(&fbdo, path + "/items/item_" + String(i) + "/name", activeCart[i].name);
      Firebase.RTDB.setInt(&fbdo, path + "/items/item_" + String(i) + "/qty", activeCart[i].quantity);
    }
    Serial.println("Transaction successfully saved to Firebase Ledger.");
  }
}

// Send an instruction to the Nextion (every instruction ends with FF FF FF).
void sendToDisplay(String cmd) {
  Nextion.print(cmd);
  Nextion.write(0xFF);
  Nextion.write(0xFF);
  Nextion.write(0xFF);
}
