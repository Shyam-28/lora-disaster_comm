#include <SPI.h>
#include <LoRa.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Preferences.h>
#include <mbedtls/gcm.h>
#include <stdint.h>
#include <string.h>

// LoRa pins
#define LORA_SS    5
#define LORA_RST   14
#define LORA_DIO0  2

// OLED
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
#define OLED_ADDR     0x3C

Adafruit_SSD1306 display(
  SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET
);

// Emergency buttons
#define SOS_BUTTON      25
#define MEDICAL_BUTTON  26
#define TRAPPED_BUTTON  27
#define STATUS_LED      4

// Simulated coordinates for GPS-bypass testing ONLY
const char *SIM_LAT = "16.494468066555925";
const char *SIM_LON = "80.49940362173314";

// DEMONSTRATION KEY ONLY: must match the receiver exactly.
// Replace this example with a securely generated random key
// before treating the system as secure.
static const uint8_t AES_KEY[32] = {
  0x91, 0x37, 0xA4, 0x2D, 0x6B, 0xE8, 0x10, 0xCF,
  0x52, 0xB9, 0x73, 0x04, 0xDA, 0x61, 0x8F, 0x26,
  0xC3, 0x45, 0x7A, 0xD0, 0x19, 0xBE, 0x64, 0xF2,
  0x08, 0xAC, 0x56, 0xE1, 0x3D, 0x97, 0x20, 0xBB
};

static const size_t GCM_NONCE_LEN = 12;
static const size_t GCM_TAG_LEN = 16;
static const size_t MAX_PLAINTEXT_LEN = 180;

Preferences noncePrefs;
uint32_t messageID = 0;
uint64_t nonceCounter = 0;
bool nonceStorageReady = false;

// Fixed per-transmitter 32-bit nonce prefix.
// Do NOT use the same prefix on another transmitter using the same key.
// This is a test-device identifier, not a secret.
static const uint8_t NONCE_PREFIX[4] = {0x54, 0x58, 0x01, 0xA7};

void showScreen(String line1, String line2, String line3) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println("VICTIM UNIT - TX");
  display.println("----------------");
  display.println(line1);
  display.println(line2);
  display.println(line3);
  display.display();
}

// Construct a 96-bit GCM nonce as:
// [4-byte unique transmitter prefix][8-byte persistent counter, big-endian].
// Counter is saved to ESP32 NVS before use, so ordinary restarts do not reuse it.
bool makeNextNonce(uint8_t nonce[GCM_NONCE_LEN]) {
  if (!nonceStorageReady) {
    Serial.println("ERROR: nonce storage not initialized");
    return false;
  }

  uint64_t saved = noncePrefs.getULong64("nonceCtr", 0ULL);
  if (saved == UINT64_MAX) {
    Serial.println("ERROR: nonce counter exhausted");
    return false;
  }

  uint64_t next = saved + 1ULL;
  size_t written = noncePrefs.putULong64("nonceCtr", next);
  uint64_t verified = noncePrefs.getULong64("nonceCtr", 0ULL);

  if (written == 0 || verified != next) {
    Serial.println("ERROR: could not persist nonce counter; refusing to transmit");
    return false;
  }

  nonceCounter = next;
  memcpy(nonce, NONCE_PREFIX, sizeof(NONCE_PREFIX));

  for (int i = 0; i < 8; i++) {
    nonce[4 + i] = (uint8_t)(next >> (56 - 8 * i));
  }
  return true;
}

bool encryptMessage(const uint8_t *plaintext, size_t plaintextLen,
                    uint8_t *outPacket, size_t &outLen) {
  if (plaintextLen == 0 || plaintextLen > MAX_PLAINTEXT_LEN) {
    Serial.println("ERROR: plaintext length invalid");
    return false;
  }

  uint8_t nonce[GCM_NONCE_LEN];
  if (!makeNextNonce(nonce)) {
    return false;
  }

  uint8_t *ciphertext = outPacket + GCM_NONCE_LEN;
  uint8_t *tag = ciphertext + plaintextLen;

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);

  int rc = mbedtls_gcm_setkey(
      &gcm, MBEDTLS_CIPHER_ID_AES, AES_KEY, 256);

  if (rc == 0) {
    rc = mbedtls_gcm_crypt_and_tag(
        &gcm,
        MBEDTLS_GCM_ENCRYPT,
        plaintextLen,
        nonce, GCM_NONCE_LEN,
        nullptr, 0,       // no additional authenticated data
        plaintext,
        ciphertext,
        GCM_TAG_LEN,
        tag);
  }

  mbedtls_gcm_free(&gcm);

  if (rc != 0) {
    Serial.printf("AES-GCM encryption failed: %d\n", rc);
    return false;
  }

  memcpy(outPacket, nonce, GCM_NONCE_LEN);
  outLen = GCM_NONCE_LEN + plaintextLen + GCM_TAG_LEN;
  return true;
}

void sendEmergency(const char *type) {
  messageID++;

  // Plaintext is only used inside this ESP32.
  // Over the air, the packet is binary: nonce || ciphertext || tag.
  String plaintext = "MSG|";
  plaintext += String(messageID);
  plaintext += "|";
  plaintext += type;
  plaintext += "|";
  plaintext += SIM_LAT;
  plaintext += "|";
  plaintext += SIM_LON;

  showScreen("Encrypting alert:", type, "Please wait...");

  uint8_t encryptedPacket[255];
  size_t encryptedLen = 0;

  if (!encryptMessage(
        (const uint8_t *)plaintext.c_str(),
        plaintext.length(),
        encryptedPacket,
        encryptedLen)) {
    showScreen("Encryption error", type, "Not transmitted");
    Serial.println("Alert NOT sent: encryption failed");
    return;
  }

  LoRa.beginPacket();
  LoRa.write(encryptedPacket, encryptedLen);
  int result = LoRa.endPacket();

  if (result == 1) {
    digitalWrite(STATUS_LED, HIGH);
    showScreen("Encrypted sent!", type,
               "ID: " + String(messageID));
    Serial.println("Encrypted LoRa packet sent.");
    Serial.print("Emergency type: ");
    Serial.println(type);
    Serial.print("Message ID: ");
    Serial.println(messageID);
    Serial.print("Packet bytes: ");
    Serial.println((unsigned int)encryptedLen);
    Serial.print("Nonce counter: ");
    Serial.println((uint32_t)(nonceCounter >> 32));
    Serial.println((uint32_t)nonceCounter);
    Serial.println("Plaintext is not printed.");
    delay(500);
    digitalWrite(STATUS_LED, LOW);
  } else {
    showScreen("Send failed!", type, "Check LoRa");
    Serial.println("LoRa transmission failed");
  }

  delay(300);
}

void setup() {
  Serial.begin(115200);

  pinMode(SOS_BUTTON, INPUT_PULLUP);
  pinMode(MEDICAL_BUTTON, INPUT_PULLUP);
  pinMode(TRAPPED_BUTTON, INPUT_PULLUP);
  pinMode(STATUS_LED, OUTPUT);

  digitalWrite(STATUS_LED, LOW);

  // Persistent nonce counter storage (ESP32 NVS).
  nonceStorageReady = noncePrefs.begin("lora-sec", false);
  if (!nonceStorageReady) {
    Serial.println("ERROR: NVS nonce storage unavailable; TX will not send.");
  }

  Wire.begin(21, 22);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("OLED initialization failed");
    while (true) delay(100);
  }

  showScreen("Starting...", "LoRa initializing", "");

  SPI.begin(18, 19, 23, LORA_SS);
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);

  if (!LoRa.begin(433E6)) {
    showScreen("LoRa ERROR!", "Check wiring", "Check 3.3V");
    Serial.println("LoRa initialization failed");
    while (true) delay(100);
  }

  LoRa.setSyncWord(0x12);

  if (nonceStorageReady) {
    Serial.println("Persistent nonce counter ready.");
    Serial.print("Next counter will be greater than: ");
    Serial.println((uint32_t)(noncePrefs.getULong64("nonceCtr", 0ULL) >> 32));
    Serial.println((uint32_t)noncePrefs.getULong64("nonceCtr", 0ULL));
  }

  showScreen("LoRa READY", "AES-GCM test mode", "Press a button");
  Serial.println("TX ready - AES-256-GCM, GPS bypass mode");
}

void loop() {
  if (digitalRead(SOS_BUTTON) == LOW) {
    delay(40);
    if (digitalRead(SOS_BUTTON) == LOW) {
      sendEmergency("I_NEED_HELP");
      while (digitalRead(SOS_BUTTON) == LOW) delay(10);
    }
  }

  if (digitalRead(MEDICAL_BUTTON) == LOW) {
    delay(40);
    if (digitalRead(MEDICAL_BUTTON) == LOW) {
      sendEmergency("MEDICAL_EMERGENCY");
      while (digitalRead(MEDICAL_BUTTON) == LOW) delay(10);
    }
  }

  if (digitalRead(TRAPPED_BUTTON) == LOW) {
    delay(40);
    if (digitalRead(TRAPPED_BUTTON) == LOW) {
      sendEmergency("I_AM_TRAPPED");
      while (digitalRead(TRAPPED_BUTTON) == LOW) delay(10);
    }
  }
}
