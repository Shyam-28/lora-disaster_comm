
#include <SPI.h>
#include <LoRa.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <mbedtls/gcm.h>
#include <string.h>

// -------- LoRa pins --------
#define LORA_SS    5
#define LORA_RST   14
#define LORA_DIO0  2

// -------- OLED --------
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
#define OLED_ADDRESS  0x3C

Adafruit_SSD1306 display(
  SCREEN_WIDTH, SCREEN_HEIGHT,
  &Wire, OLED_RESET
);

// -------- RX hardware --------
#define BUZZER_PIN  13
#define ALERT_LED   15
#define OFF_BUTTON  26

// -------- Default coordinates --------
const double DEFAULT_LAT = 16.494468066555925;
const double DEFAULT_LON = 80.49940362173314;

// DEMONSTRATION KEY ONLY: this example key was shown in the chat.
// Generate a fresh random 32-byte key before real use and keep it secret.
// The transmitter and receiver must contain exactly the same key.
static const uint8_t AES_KEY[32] = {
  0x91, 0x37, 0xA4, 0x2D, 0x6B, 0xE8, 0x10, 0xCF,
  0x52, 0xB9, 0x73, 0x04, 0xDA, 0x61, 0x8F, 0x26,
  0xC3, 0x45, 0x7A, 0xD0, 0x19, 0xBE, 0x64, 0xF2,
  0x08, 0xAC, 0x56, 0xE1, 0x3D, 0x97, 0x20, 0xBB
};

static const size_t GCM_NONCE_LEN = 12;
static const size_t GCM_TAG_LEN = 16;
static const size_t GCM_OVERHEAD = GCM_NONCE_LEN + GCM_TAG_LEN;

// -------- Alarm state --------
bool alarmActive = false;

// -------- Display status --------
void showMessage(const String &title,
                 const String &line1,
                 const String &line2 = "") {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.println(title);
  display.println("---------------------");

  display.setCursor(0, 20);
  display.println(line1);

  display.setCursor(0, 34);
  display.println(line2);

  display.display();
}

void activateAlarm() {
  alarmActive = true;
  digitalWrite(BUZZER_PIN, HIGH);
  digitalWrite(ALERT_LED, HIGH);
}

void turnAlarmOff() {
  alarmActive = false;
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(ALERT_LED, LOW);

  Serial.println("Alarm acknowledged and turned OFF");
  showMessage("ALERT ACKNOWLEDGED",
              "Buzzer turned OFF",
              "Monitoring LoRa...");
}

void setup() {
  Serial.begin(115200);

  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(ALERT_LED, OUTPUT);
  pinMode(OFF_BUTTON, INPUT_PULLUP);

  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(ALERT_LED, LOW);

  Wire.begin(21, 22);

  if (!display.begin(SSD1306_SWITCHCAPVCC,
                     OLED_ADDRESS)) {
    Serial.println("OLED initialization failed");
    while (true) {
      delay(100);
    }
  }

  showMessage("RESCUE CENTRE",
              "Initializing LoRa...");

  SPI.begin(18, 19, 23, LORA_SS);
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);

  if (!LoRa.begin(433E6)) {
    Serial.println("LoRa initialization failed");
    showMessage("LORA ERROR", "Check RA-02 wiring");

    while (true) {
      delay(100);
    }
  }

  LoRa.setSyncWord(0x12);

  Serial.println("Rescue Centre ready");
  showMessage("RESCUE CENTRE",
              "Ready for alerts",
              "Waiting for LoRa...");
}

void loop() {
  // -------- OFF button with debounce --------
  static bool lastReading = HIGH;
  static bool stableState = HIGH;
  static unsigned long debounceTime = 0;

  bool reading = digitalRead(OFF_BUTTON);

  if (reading != lastReading) {
    debounceTime = millis();
    lastReading = reading;
  }

  if (millis() - debounceTime >= 35) {
    if (reading != stableState) {
      stableState = reading;

      if (stableState == LOW && alarmActive) {
        turnAlarmOff();
      }
    }
  }

  // -------- Receive LoRa packet --------
  int packetSize = LoRa.parsePacket();

  if (packetSize <= 0) {
    return;
  }

  // Encrypted packet format:
  // [12-byte nonce][ciphertext][16-byte AES-GCM authentication tag]
  // Do not print raw packets as text: encrypted bytes are binary.
  const int MAX_PACKET_LEN = 255;
  uint8_t packet[MAX_PACKET_LEN];
  int received = 0;

  while (LoRa.available() && received < MAX_PACKET_LEN) {
    packet[received++] = (uint8_t)LoRa.read();
  }

  int rssi = LoRa.packetRssi();

  Serial.println("\nLoRa packet received (encrypted)");
  Serial.print("Packet bytes: ");
  Serial.println(received);
  Serial.print("RSSI: ");
  Serial.println(rssi);

  if (received < (int)GCM_OVERHEAD) {
    Serial.println("Rejected: packet too short for nonce and tag");
    return;
  }

  const uint8_t *nonce = packet;
  const uint8_t *ciphertext = packet + GCM_NONCE_LEN;
  const size_t ciphertextLen = received - GCM_OVERHEAD;
  const uint8_t *tag = packet + GCM_NONCE_LEN + ciphertextLen;

  if (ciphertextLen == 0 || ciphertextLen > 220) {
    Serial.println("Rejected: invalid ciphertext length");
    return;
  }

  uint8_t plaintext[221] = {0};
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);

  int rc = mbedtls_gcm_setkey(
      &gcm, MBEDTLS_CIPHER_ID_AES, AES_KEY, 256);

  if (rc == 0) {
    rc = mbedtls_gcm_auth_decrypt(
        &gcm,
        ciphertextLen,
        nonce, GCM_NONCE_LEN,
        nullptr, 0,          // no additional authenticated data
        tag, GCM_TAG_LEN,
        ciphertext,
        plaintext);
  }

  mbedtls_gcm_free(&gcm);

  if (rc != 0) {
    Serial.println("AUTHENTICATION FAILED: wrong key or modified packet");
    // Critical: do not activate buzzer or update emergency display.
    return;
  }

  plaintext[ciphertextLen] = '\0';
  String message = String((char *)plaintext);
  Serial.println("AES-GCM authentication successful");

  // Plaintext format remains:
  // MSG|ID|TYPE|LAT|LON
  String fields[5];
  int fieldCount = 0;
  int fieldStart = 0;

  for (int i = 0; i <= message.length() && fieldCount < 5; i++) {
    if (i == message.length() || message.charAt(i) == '|') {
      fields[fieldCount++] = message.substring(fieldStart, i);
      fieldStart = i + 1;
    }
  }

  if (fieldCount != 5 || fields[0] != "MSG" ||
      fields[1].length() == 0 || fields[2].length() == 0) {
    Serial.println("Rejected: invalid decrypted message format");
    return;
  }

  String messageID = fields[1];
  String emergencyType = fields[2];

  // Use coordinates sent by TX.
  // Fall back to the requested defaults if invalid.
  double latitude = fields[3].toDouble();
  double longitude = fields[4].toDouble();

  if (fields[3].length() == 0 ||
      fields[4].length() == 0 ||
      (latitude == 0.0 && longitude == 0.0)) {
    latitude = DEFAULT_LAT;
    longitude = DEFAULT_LON;
  }

  // Only an authenticated, correctly formatted emergency activates the alarm.
  activateAlarm();

  // -------- OLED alert display --------
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.println("!!! EMERGENCY !!!");

  display.setCursor(0, 12);
  display.print("ID: ");
  display.println(messageID);

  display.setCursor(0, 23);
  display.println(emergencyType);

  display.setCursor(0, 34);
  display.print("Lat:");
  display.println(latitude, 6);

  display.setCursor(0, 44);
  display.print("Lon:");
  display.println(longitude, 6);

  display.setCursor(0, 55);
  display.println("Press OFF to silence");

  display.display();

  Serial.print("Latitude: ");
  Serial.println(latitude, 12);
  Serial.print("Longitude: ");
  Serial.println(longitude, 12);
  Serial.println("Alarm activated!");
}
