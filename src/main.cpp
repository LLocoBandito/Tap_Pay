#include <Arduino.h>
#include <Adafruit_Fingerprint.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <mbedtls/base64.h>
#include "MC_Keypad_I2C.h"
#include "secrets.h"

// --- KONFIGURASI PIN & ALAMAT ---
#define LCD_ADDR     0x27 
#define KEYPAD_ADDR  0x21 
#define BUZZER_PIN   23
#define I2C_SDA      21
#define I2C_SCL      22
#define RED_LED_PIN    26   // LED merah  -> D26
#define GREEN_LED_PIN  25   // LED hijau  -> D25

// --- KEAMANAN & KAPASITAS FINGERPRINT ---
#define MIN_MATCH_SCORE  60   // tolak match 1:N di bawah skor ini (tune 50-80 stlh ukur di hardware)
#define SENSOR_CAPACITY  127  // fallback; nilai asli dibaca dari finger.capacity saat boot

// --- INSTRUMENTASI PENGUJIAN (UAS BAB VIII) ---
// Set ke 0 untuk menonaktifkan SEMUA log [METRIK]/[KONEKSI] tanpa mengubah perilaku alat.
// Saat aktif (1): firmware mencetak waktu pencocokan sensor (8.3), durasi tiap panggilan
// API (8.4), durasi sinkronisasi template saat boot (8.4), serta penghitung reconnect
// Wi-Fi & rasio transaksi sukses (8.5). Baca dari Serial Monitor @115200.
#define METRICS 1

LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);
KeypadI2C keypad(KEYPAD_ADDR);
HardwareSerial mySerial(2);
Adafruit_Fingerprint finger = Adafruit_Fingerprint(&mySerial);

bool lcdStatus = true;
bool debugMode = false;
uint16_t gSensorCapacity = SENSOR_CAPACITY;  // diisi dari sensor saat setup()

#if METRICS
uint32_t gReconnectCount = 0;   // jumlah reconnect Wi-Fi sukses (uji keandalan 8.5)
uint32_t gPayTotal       = 0;   // total transaksi pembayaran yang dikirim ke API
uint32_t gPaySuccess     = 0;   // transaksi pembayaran yang sukses
#endif

// --- PROTOTIPE FUNGSI ---
void showMenuLCD();
void showProductionMenu();
void showDebugMenu();
void enrollFingerprint(int id, bool checkDuplicate = false);
void enrollMultiAngle(int baseID);
void connectWiFi();
bool apiPing(String& outTerminalCode);
bool apiUserByFingerprint(int fingerprintId, int& outUserId, String& outName, String& outErrCode);
bool apiCheckBalance(int userId, const String& pin, long& outBalance, String& outFormatted, String& outName, String& outErrCode);
bool apiEnroll(int userId, int fingerprintId, const String& templateB64, String& outName, String& outErrCode);
bool apiPay(int userId, long amount, const String& pin, long& outBalanceAfter, String& outUserName, String& outErrCode);
String getPinFromKeypad();
long getNumberFromKeypad(int maxDigits, long maxValue);
long getAmountFromKeypad();
String formatRupiah(long val);
void doCheckBalance();
void doEnrollWithAPI();
void doPayment();

bool as608WriteCommand(uint8_t code, const uint8_t* data, uint16_t dataLen);
bool as608ReadPacket(uint8_t* outBuf, uint16_t maxLen, uint16_t& outDataLen, uint8_t& outPid, uint32_t timeoutMs);
bool exportTemplate(uint8_t slot, uint8_t* outBuf, uint16_t maxLen, uint16_t& outLen);
bool importTemplate(uint8_t slot, const uint8_t* inBuf, uint16_t inLen);
String bytesToBase64(const uint8_t* bytes, size_t len);
bool base64ToBytes(const String& s, uint8_t* outBuf, size_t maxLen, size_t& outLen);
int syncTemplatesFromAPI();
bool ensureWiFi(uint32_t maxWaitMs = 5000);
unsigned long lastApiOkMs = 0;
uint8_t getFingerprintID();
int getIDFromKeypad();
void handleProductionMenu(char key);
void handleDebugMenu(char key);
void toggleLCD();
void manageDatabase();
void beepOK();
void beepFail();
void testLEDs();
int findFreeSlot();

void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  pinMode(RED_LED_PIN, OUTPUT);
  digitalWrite(RED_LED_PIN, LOW);
  pinMode(GREEN_LED_PIN, OUTPUT);
  digitalWrite(GREEN_LED_PIN, LOW);
  testLEDs();   // POST: blink kedua LED segera saat boot

  Wire.begin(I2C_SDA, I2C_SCL);
  keypad.begin();
  
  lcd.init();
  lcd.backlight();
  lcd.print("Sistem Ready");

  mySerial.begin(57600, SERIAL_8N1, 16, 17); // RX=16, TX=17 (ditukar dari 17,16)
  finger.begin(57600);

  if (finger.verifyPassword()) {
    Serial.println("[Setup] Sensor sidik jari OK");
    beepOK();
  } else {
    Serial.println("[Setup] Sensor sidik jari TIDAK DITEMUKAN");
    beepFail();
  }

  finger.getParameters();  // isi finger.capacity dari sensor
  gSensorCapacity = (finger.capacity > 0) ? finger.capacity : SENSOR_CAPACITY;
  Serial.print("[Setup] Kapasitas sensor = "); Serial.println(gSensorCapacity);

  finger.getTemplateCount();
  Serial.print("[Setup] Jumlah template tersimpan: ");
  Serial.println(finger.templateCount);

  connectWiFi();

  if (WiFi.status() == WL_CONNECTED) {
    String terminalCode;
    if (apiPing(terminalCode)) {
      lcd.clear();
      lcd.print("API OK");
      lcd.setCursor(0, 1);
      lcd.print(terminalCode);
      beepOK();
      delay(1500);

      int synced = syncTemplatesFromAPI();
      if (synced >= 0) {
        lcd.clear();
        lcd.print("Sync templates");
        lcd.setCursor(0, 1);
        lcd.print("OK: ");
        lcd.print(synced);
        lcd.print(" tpl");
        beepOK();
        delay(2000);
      }
    } else {
      lcd.clear();
      lcd.print("API tidak respon");
      lcd.setCursor(0, 1);
      lcd.print("Cek key/server");
      beepFail();
      delay(2500);
    }
  }

  delay(500);
  showMenuLCD();
}

void loop() {
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "WIPE") {
      Serial.println("⚠️  Ketik YES (huruf besar) untuk konfirmasi HAPUS SEMUA template:");
      lcd.clear();
      lcd.print("Konfirmasi WIPE");
      lcd.setCursor(0, 1);
      lcd.print("di Serial...");
      unsigned long confStart = millis();
      while (!Serial.available() && (millis() - confStart < 15000)) yield();
      if (!Serial.available()) {
        Serial.println("Timeout konfirmasi, dibatalkan.");
        showMenuLCD();
        return;
      }
      String conf = Serial.readStringUntil('\n');
      conf.trim();
      if (conf == "YES") {
        Serial.println("Menghapus semua template...");
        uint8_t r = finger.emptyDatabase();
        Serial.print("emptyDatabase() = 0x"); Serial.println(r, HEX);
        finger.getTemplateCount();
        Serial.print("Template tersisa: ");
        Serial.println(finger.templateCount);
        lcd.clear();
        if (r == FINGERPRINT_OK) {
          lcd.print("DB Wiped OK");
          lcd.setCursor(0, 1);
          lcd.print("Total: ");
          lcd.print(finger.templateCount);
          beepOK(); delay(100); beepOK();
        } else {
          lcd.print("Wipe Gagal");
          lcd.setCursor(0, 1);
          lcd.print("Kode: 0x");
          lcd.print(r, HEX);
          beepFail();
        }
        delay(3000);
      } else {
        Serial.println("Dibatalkan (input bukan YES)");
      }
      showMenuLCD();
    } else if (cmd.startsWith("EXPORT ")) {
      int slot = cmd.substring(7).toInt();
      if (slot >= 1 && slot <= 127) {
        uint8_t buf[768];
        uint16_t len = 0;
        Serial.print("=== Export template slot "); Serial.print(slot); Serial.println(" ===");
        if (exportTemplate((uint8_t)slot, buf, sizeof(buf), len)) {
          String b64 = bytesToBase64(buf, len);
          Serial.print("Bytes: "); Serial.println(len);
          Serial.print("Base64 length: "); Serial.println(b64.length());
          Serial.println("--- BEGIN TEMPLATE ---");
          Serial.println(b64);
          Serial.println("--- END TEMPLATE ---");
        } else {
          Serial.println("Export gagal");
        }
      } else {
        Serial.println("Usage: EXPORT <slot 1-127>");
      }
    } else if (cmd == "TESTLED") {
      Serial.println("Menjalankan test LED...");
      testLEDs();
    } else if (cmd.length() > 0) {
      Serial.print("Command tidak dikenal: ");
      Serial.println(cmd);
      Serial.println("Available: WIPE, EXPORT <slot>, TESTLED");
    }
  }

  char key = keypad.getKey();
  if (!key) return;

  if (debugMode) {
    if (key == '#') {
      debugMode = false;
      Serial.println("[Menu] Kembali ke Production");
      beepOK();
      showMenuLCD();
    } else if (key == 'D') {
      toggleLCD();
    } else if (lcdStatus) {
      handleDebugMenu(key);
    }
  } else {
    if (key == 'D') {
      debugMode = true;
      Serial.println("[Menu] Masuk Debug");
      beepOK();
      showMenuLCD();
    } else if (lcdStatus) {
      handleProductionMenu(key);
    }
  }
}

void toggleLCD() {
  lcdStatus = !lcdStatus; 
  if (lcdStatus) {
    lcd.backlight();
    lcd.display();
    beepOK();
    showMenuLCD();
  } else {
    lcd.clear();
    lcd.print("Layar OFF...");
    delay(500);
    lcd.noBacklight();
    lcd.noDisplay();
    digitalWrite(BUZZER_PIN, HIGH);
    delay(100);
    digitalWrite(BUZZER_PIN, LOW);
  }
}

void handleProductionMenu(char key) {
  if (key == 'A') {
    doPayment();
    showMenuLCD();
  }
  else if (key == 'B') {
    doCheckBalance();
    showMenuLCD();
  }
  else if (key == 'C') {
    doEnrollWithAPI();
    showMenuLCD();
  }
}

void handleDebugMenu(char key) {
  if (key == 'A') {
    lcd.clear();
    lcd.print("Mode: Enroll");
    lcd.setCursor(0, 1);
    lcd.print("ID: ");
    int id = getIDFromKeypad();
    if (id != -1) enrollFingerprint(id);
    showMenuLCD();
  }
  else if (key == 'B') {
    lcd.clear();
    lcd.print("Mode: Scan");
    lcd.setCursor(0, 1);
    lcd.print("Tempel Jari...");
    Serial.println("[Scan] Mulai, tempel jari (timeout 15s)");
    unsigned long start = millis();
    bool found = false;
    while (millis() - start < 15000) {
      if (getFingerprintID() == FINGERPRINT_OK) { found = true; break; }
      yield();
    }
    if (!found) {
      lcd.clear();
      lcd.print("Gagal/Timeout");
      Serial.println("[Scan] Timeout - tidak ada match");
      beepFail();
    }
    delay(2000);
    showMenuLCD();
  }
  else if (key == 'C') {
    manageDatabase();
    showMenuLCD();
  }
  else if (key == '*') {
    lcd.clear();
    lcd.print("Multi-Sudut");
    lcd.setCursor(0, 1);
    lcd.print("ID Awal: ");
    int baseID = getIDFromKeypad();
    if (baseID != -1) enrollMultiAngle(baseID);
    showMenuLCD();
  }
}

void manageDatabase() {
  lcd.clear();
  lcd.print("A:Lihat B:Hapus");
  lcd.setCursor(0, 1);
  lcd.print("#:Keluar");
  
  while (true) {
    char mode = keypad.getKey();
    if (mode == '#') return;
    
    // --- MODE LIHAT / NAVIGASI ---
    if (mode == 'A') {
      int currentID = 1;
      while (true) {
        lcd.clear();
        lcd.print("Cek ID: "); lcd.print(currentID);
        lcd.setCursor(0, 1);
        
        if (finger.loadModel(currentID) == FINGERPRINT_OK) lcd.print("Status: ISI");
        else lcd.print("Status: KOSONG");
        
        char nav = keypad.getKey();
        if (nav == 'B' && currentID < 127) { currentID++; beepOK(); }
        if (nav == 'A' && currentID > 1) { currentID--; beepOK(); }
        if (nav == '#') break;
        yield();
      }
      return;
    }
    
    // --- MODE HAPUS ---
    if (mode == 'B') {
      lcd.clear();
      lcd.print("Hapus ID: ");
      int idHapus = getIDFromKeypad();
      if (idHapus != -1) {
        lcd.clear();
        lcd.print("Yakin Hapus?");
        lcd.setCursor(0, 1);
        lcd.print("*:Ya  #:Batal");
        
        while (true) {
          char confirm = keypad.getKey();
          if (confirm == '*') {
            if (finger.deleteModel(idHapus) == FINGERPRINT_OK) {
              lcd.clear(); lcd.print("Terhapus!");
              beepOK(); delay(100); beepOK();
            } else {
              lcd.clear(); lcd.print("Gagal Hapus!");
              beepFail();
            }
            delay(2000);
            break;
          }
          if (confirm == '#') break;
          yield();
        }
      }
      return;
    }
    yield();
  }
}

int getIDFromKeypad() {
  String input = "";
  while (true) {
    char key = keypad.getKey();
    if (key >= '0' && key <= '9') {
      if (input.length() >= 3) {
        beepFail();
        continue;
      }
      input += key;
      lcd.setCursor(10, 0);
      lcd.print("    ");
      lcd.setCursor(10, 0);
      lcd.print(input);
      beepOK();
    }
    else if (key == '*') {
      if (input.length() > 0) {
        int id = input.toInt();
        if (id >= 1 && id <= 127) {
          beepOK();
          return id;
        }
        lcd.clear();
        lcd.print("ID 1-127 saja!");
        lcd.setCursor(0, 1);
        lcd.print("Anda input: ");
        lcd.print(id);
        beepFail();
        delay(2000);
        return -1;
      }
    }
    else if (key == '#') { beepFail(); return -1; }
    yield();
  }
}

void enrollFingerprint(int id, bool checkDuplicate) {
  const int MAX_ATTEMPTS = 3;
  int p = -1;
  bool modelOk = false;

  Serial.print("[Enroll] ID="); Serial.print(id); Serial.println(" mulai");

  for (int attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
    Serial.print("[Enroll] Percobaan "); Serial.print(attempt);
    Serial.print("/"); Serial.println(MAX_ATTEMPTS);

    if (attempt > 1) {
      lcd.clear();
      lcd.print("Coba lagi (");
      lcd.print(attempt); lcd.print("/");
      lcd.print(MAX_ATTEMPTS); lcd.print(")");
      lcd.setCursor(0, 1);
      lcd.print("Jari & pos sama");
      delay(2000);
    }

    lcd.clear();
    lcd.print("ID: "); lcd.print(id);
    lcd.setCursor(0, 1);
    lcd.print("Tempel Jari");
    while ((p = finger.getImage()) != FINGERPRINT_OK) yield();
    Serial.println("[Enroll] image1 captured");

    p = finger.image2Tz(1);
    Serial.print("[Enroll] image2Tz(1) = 0x"); Serial.println(p, HEX);
    if (p != FINGERPRINT_OK) {
      lcd.clear(); lcd.print("Gambar 1 Jelek");
      lcd.setCursor(0, 1); lcd.print("Kode: 0x"); lcd.print(p, HEX);
      beepFail();
      delay(2000);

      lcd.clear();
      lcd.print("Lepas Jari");
      delay(1000);
      while (finger.getImage() != FINGERPRINT_NOFINGER) yield();
      continue;
    }
    beepOK();

    if (checkDuplicate) {
      uint8_t s = finger.fingerSearch();   // cari CharBuffer1 (jari ini) di library; tidak merusak buffer
      if (s == FINGERPRINT_OK && finger.confidence >= MIN_MATCH_SCORE) {
        lcd.clear(); lcd.print("Jari Sdh Terdaftar");
        lcd.setCursor(0, 1); lcd.print("Slot ID: "); lcd.print(finger.fingerID);
        Serial.print("[Enroll] DUPLIKAT match ID="); Serial.print(finger.fingerID);
        Serial.print(" skor="); Serial.println(finger.confidence);
        beepFail(); delay(3000);
        return;   // batal sebelum storeModel
      }
    }

    lcd.clear();
    lcd.print("Lepas Jari");
    delay(1000);
    while (finger.getImage() != FINGERPRINT_NOFINGER) yield();

    lcd.clear();
    lcd.print("Tempel Lagi");
    lcd.setCursor(0, 1);
    lcd.print("Posisi SAMA");
    while ((p = finger.getImage()) != FINGERPRINT_OK) yield();
    Serial.println("[Enroll] image2 captured");

    p = finger.image2Tz(2);
    Serial.print("[Enroll] image2Tz(2) = 0x"); Serial.println(p, HEX);
    if (p != FINGERPRINT_OK) {
      lcd.clear(); lcd.print("Gambar 2 Jelek");
      lcd.setCursor(0, 1); lcd.print("Kode: 0x"); lcd.print(p, HEX);
      beepFail();
      delay(2000);

      lcd.clear();
      lcd.print("Lepas Jari");
      delay(1000);
      while (finger.getImage() != FINGERPRINT_NOFINGER) yield();
      continue;
    }

    p = finger.createModel();
    Serial.print("[Enroll] createModel = 0x"); Serial.println(p, HEX);
    if (p == FINGERPRINT_OK) {
      modelOk = true;
      break;
    }

    Serial.println("[Enroll] MISMATCH — kedua jari tidak cocok, retry");
    lcd.clear();
    lcd.print("Tidak Cocok!");
    lcd.setCursor(0, 1);
    lcd.print("(");
    lcd.print(attempt); lcd.print("/");
    lcd.print(MAX_ATTEMPTS); lcd.print(")");
    beepFail();
    delay(2000);

    lcd.clear();
    lcd.print("Lepas Jari");
    delay(1000);
    while (finger.getImage() != FINGERPRINT_NOFINGER) yield();
  }

  if (!modelOk) {
    lcd.clear();
    lcd.print("Gagal 3x");
    lcd.setCursor(0, 1);
    lcd.print("Cek jari & ulang");
    Serial.println("[Enroll] Gagal setelah 3 percobaan, give up");
    beepFail(); delay(200); beepFail();
    delay(4000);
    return;
  }

  p = finger.storeModel(id);
  Serial.print("[Enroll] storeModel("); Serial.print(id);
  Serial.print(") = 0x"); Serial.println(p, HEX);
  if (p == FINGERPRINT_OK) {
    lcd.clear(); lcd.print("Sukses Simpan!");
    lcd.setCursor(0, 1); lcd.print("ID: "); lcd.print(id);
    beepOK(); delay(100); beepOK();
    finger.getTemplateCount();
    Serial.print("[Enroll] Total template sekarang: ");
    Serial.println(finger.templateCount);
  } else if (p == FINGERPRINT_BADLOCATION || p == FINGERPRINT_FLASHERR) {
    lcd.clear(); lcd.print("Memori Penuh/Err");
    lcd.setCursor(0, 1); lcd.print("Kode: 0x"); lcd.print(p, HEX);
    Serial.println("[Enroll] storeModel gagal: kapasitas/flash");
    beepFail();
  } else {
    lcd.clear(); lcd.print("Gagal: Store");
    lcd.setCursor(0, 1); lcd.print("Kode: 0x"); lcd.print(p, HEX);
    beepFail();
  }
  delay(3000);
}

void enrollMultiAngle(int baseID) {
  if (baseID < 1 || baseID > 125) {
    lcd.clear();
    lcd.print("ID Awal 1-125");
    lcd.setCursor(0, 1);
    lcd.print("(butuh 3 slot)");
    Serial.println("[MultiEnroll] baseID di luar range valid (1-125)");
    beepFail();
    delay(2500);
    return;
  }

  const char* hints[3] = {"Tegak Lurus", "Miring Kiri", "Miring Kanan"};
  Serial.print("[MultiEnroll] base=");
  Serial.print(baseID);
  Serial.print(" -> slot ");
  Serial.print(baseID); Serial.print(", ");
  Serial.print(baseID + 1); Serial.print(", ");
  Serial.println(baseID + 2);

  for (int i = 0; i < 3; i++) {
    int id = baseID + i;
    lcd.clear();
    lcd.print("Sudut ");
    lcd.print(i + 1);
    lcd.print("/3 ID:");
    lcd.print(id);
    lcd.setCursor(0, 1);
    lcd.print(hints[i]);
    Serial.print("[MultiEnroll] Sudut ");
    Serial.print(i + 1);
    Serial.print(" - ");
    Serial.print(hints[i]);
    Serial.print(" -> ID=");
    Serial.println(id);
    beepOK();
    delay(2500);
    enrollFingerprint(id);
  }

  lcd.clear();
  lcd.print("Multi Selesai");
  lcd.setCursor(0, 1);
  lcd.print("3 slot tersimpan");
  Serial.println("[MultiEnroll] Selesai 3 sudut");
  beepOK(); delay(100); beepOK(); delay(100); beepOK();
  delay(2500);
}

uint8_t getFingerprintID() {
  uint8_t p = finger.getImage();
  if (p == FINGERPRINT_NOFINGER) return p;
  if (p != FINGERPRINT_OK) {
    Serial.print("[Scan] getImage() gagal, kode=0x");
    Serial.println(p, HEX);
    return p;
  }
  Serial.println("[Scan] getImage() = OK");
#if METRICS
  unsigned long tScan0 = millis();   // mulai ukur waktu pencocokan (uji akurasi 8.3)
#endif

  p = finger.image2Tz();
  if (p != FINGERPRINT_OK) {
    Serial.print("[Scan] image2Tz() gagal, kode=0x");
    Serial.println(p, HEX);
    lcd.clear();
    lcd.print("Gambar Jelek");
    lcd.setCursor(0, 1);
    lcd.print("Coba Lagi...");
    beepFail();
    delay(800);
    lcd.clear();
    lcd.print("Mode: Scan");
    lcd.setCursor(0, 1);
    lcd.print("Tempel Jari...");
    return p;
  }
  Serial.println("[Scan] image2Tz() = OK");

  p = finger.fingerSearch();
#if METRICS
  unsigned long scanMs = millis() - tScan0;   // waktu pencocokan (image2Tz + fingerSearch)
#endif
  if (p == FINGERPRINT_OK && finger.confidence < MIN_MATCH_SCORE) {
#if METRICS
    Serial.print("[METRIK] tx=SCAN result=LOWCONF match_ms="); Serial.print(scanMs);
    Serial.print(" conf="); Serial.print(finger.confidence);
    Serial.print(" fp="); Serial.println(finger.fingerID);
#endif
    Serial.print("[Scan] match skor rendah="); Serial.println(finger.confidence);
    lcd.clear();
    lcd.print("Skor Rendah");
    lcd.setCursor(0, 1);
    lcd.print("Coba Lagi...");
    beepFail();
    delay(800);
    lcd.clear();
    lcd.print("Mode: Scan");
    lcd.setCursor(0, 1);
    lcd.print("Tempel Jari...");
    return FINGERPRINT_NOTFOUND;
  } else if (p == FINGERPRINT_OK) {
#if METRICS
    Serial.print("[METRIK] tx=SCAN result=MATCH match_ms="); Serial.print(scanMs);
    Serial.print(" conf="); Serial.print(finger.confidence);
    Serial.print(" fp="); Serial.println(finger.fingerID);
#endif
    Serial.print("[Scan] fingerSearch() = OK, ID=");
    Serial.print(finger.fingerID);
    Serial.print(" confidence=");
    Serial.println(finger.confidence);
    lcd.clear();
    lcd.print("ID: "); lcd.print(finger.fingerID);
    lcd.setCursor(0, 1);
    lcd.print("Berhasil!");
    beepOK();
  } else if (p == FINGERPRINT_NOTFOUND) {
#if METRICS
    Serial.print("[METRIK] tx=SCAN result=NOTFOUND match_ms="); Serial.println(scanMs);
#endif
    Serial.println("[Scan] fingerSearch() = NOTFOUND (jari tidak match)");
    lcd.clear();
    lcd.print("Tidak Cocok");
    lcd.setCursor(0, 1);
    lcd.print("Coba Lagi...");
    beepFail();
    delay(800);
    lcd.clear();
    lcd.print("Mode: Scan");
    lcd.setCursor(0, 1);
    lcd.print("Tempel Jari...");
  } else {
    Serial.print("[Scan] fingerSearch() error, kode=0x");
    Serial.println(p, HEX);
  }
  return p;
}

void showMenuLCD() {
  if (debugMode) {
    showDebugMenu();
  } else {
    showProductionMenu();
  }
}

void showProductionMenu() {
  lcd.clear();
  lcd.print("A:Bayar B:Saldo");
  lcd.setCursor(0, 1);
  lcd.print("C:Enrol D:Debug");

  char indicator = '?';
  if (WiFi.status() == WL_CONNECTED) {
    if (lastApiOkMs > 0 && (millis() - lastApiOkMs) < 120000UL) {
      indicator = '*';
    } else {
      indicator = '.';
    }
  } else {
    indicator = 'x';
  }
  lcd.setCursor(15, 0);
  lcd.print(indicator);
}

void showDebugMenu() {
  lcd.clear();
  lcd.print("A:Enrol *:Multi");
  lcd.setCursor(0, 1);
  lcd.print("B:Scn C:Db #:Bk");
}

void beepOK() {
  digitalWrite(BUZZER_PIN, HIGH);
  delay(150); 
  digitalWrite(BUZZER_PIN, LOW);
}

void beepFail() {
  for(int i = 0; i < 3; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(100);
    digitalWrite(BUZZER_PIN, LOW);
    delay(100);
  }
}

void testLEDs() {
  Serial.println("[TEST] LED merah (D26) ON");
  digitalWrite(RED_LED_PIN, HIGH);
  delay(400);
  digitalWrite(RED_LED_PIN, LOW);
  delay(200);
  Serial.println("[TEST] LED hijau (D25) ON");
  digitalWrite(GREEN_LED_PIN, HIGH);
  delay(400);
  digitalWrite(GREEN_LED_PIN, LOW);
  Serial.println("[TEST] Selesai - kedua LED seharusnya sempat menyala.");
}

// Cari slot kosong pertama (1..kapasitas sensor). Kembalikan -1 jika penuh.
// loadModel() OK = slot terisi; gagal = slot kosong.
int findFreeSlot() {
  for (int i = 1; i <= (int)gSensorCapacity; i++) {
    if (finger.loadModel(i) != FINGERPRINT_OK) {
      return i;
    }
    yield();
  }
  return -1;
}

bool ensureWiFi(uint32_t maxWaitMs) {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.println("[WiFi] Lost, reconnecting...");
  WiFi.reconnect();
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < maxWaitMs) {
    delay(200);
    yield();
  }
  bool ok = WiFi.status() == WL_CONNECTED;
  Serial.print("[WiFi] reconnect ");
  Serial.println(ok ? "OK" : "GAGAL");
#if METRICS
  if (ok) {
    gReconnectCount++;
    Serial.print("[KONEKSI] reconnect_total="); Serial.println(gReconnectCount);
  }
#endif
  return ok;
}

bool apiPing(String& outTerminalCode) {
  if (!ensureWiFi()) {
    Serial.println("[API] WiFi tidak terhubung, skip ping");
    return false;
  }

  HTTPClient http;
  String url = String(API_BASE_URL) + "/api/v1/terminal/ping";
  Serial.print("[API] GET ");
  Serial.println(url);

  http.begin(url);
  http.addHeader("X-Terminal-Key", TERMINAL_API_KEY);
  http.addHeader("Accept", "application/json");
  http.setTimeout(8000);

  int code = http.GET();
  String payload = http.getString();
  http.end();

  Serial.print("[API] HTTP ");
  Serial.println(code);
  Serial.print("[API] body: ");
  Serial.println(payload);

  if (code != 200) {
    return false;
  }

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.print("[API] JSON parse error: ");
    Serial.println(err.c_str());
    return false;
  }

  const char* terminal = doc["data"]["terminal"] | doc["terminal"] | "";
  outTerminalCode = String(terminal);
  if (outTerminalCode.length() == 0) {
    outTerminalCode = "OK";
  }
  lastApiOkMs = millis();
  return true;
}

void connectWiFi() {
  lcd.clear();
  lcd.print("WiFi: connecting");
  lcd.setCursor(0, 1);
  lcd.print(WIFI_SSID);

  Serial.print("[WiFi] Connecting ke SSID: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  const unsigned long timeoutMs = 20000;
  unsigned long start = millis();
  int dotCol = 0;

  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(500);
    Serial.print(".");
    lcd.setCursor(dotCol % 16, 1);
    lcd.print(".");
    dotCol++;
    yield();
  }
  Serial.println();

  lcd.clear();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WiFi] Terhubung! IP: ");
    Serial.println(WiFi.localIP());
    Serial.print("[WiFi] RSSI: ");
    Serial.print(WiFi.RSSI());
    Serial.println(" dBm");

    lcd.print("WiFi OK");
    lcd.setCursor(0, 1);
    lcd.print(WiFi.localIP().toString());
    beepOK();
  } else {
    Serial.println("[WiFi] GAGAL connect (timeout 20s)");
    Serial.println("[WiFi] Cek SSID/password di include/secrets.h");

    lcd.print("WiFi GAGAL");
    lcd.setCursor(0, 1);
    lcd.print("Cek secrets.h");
    beepFail();
  }
  delay(2500);
}

String getPinFromKeypad() {
  String pin = "";
  Serial.println("[PIN] Input 4 digit, # batal, * confirm");
  while (true) {
    char key = keypad.getKey();
    if (key >= '0' && key <= '9') {
      if (pin.length() < 4) {
        pin += key;
        lcd.setCursor(6, 1);
        for (int i = 0; i < pin.length(); i++) lcd.print('*');
        for (int i = pin.length(); i < 4; i++) lcd.print('_');
        beepOK();
      } else {
        beepFail();
      }
    } else if (key == '*') {
      if (pin.length() == 4) {
        beepOK();
        return pin;
      }
      beepFail();
    } else if (key == '#') {
      Serial.println("[PIN] Dibatalkan user");
      beepFail();
      return "";
    }
    yield();
  }
}

bool apiUserByFingerprint(int fingerprintId, int& outUserId, String& outName, String& outErrCode) {
  if (!ensureWiFi()) {
    outErrCode = "NO_WIFI";
    return false;
  }

  HTTPClient http;
  String url = String(API_BASE_URL) + "/api/v1/terminal/user-by-fingerprint/" + String(fingerprintId);
  Serial.print("[API] GET ");
  Serial.println(url);

  http.begin(url);
  http.addHeader("X-Terminal-Key", TERMINAL_API_KEY);
  http.addHeader("Accept", "application/json");
  http.setTimeout(8000);

  unsigned long tApi0 = millis();
  int code = http.GET();
  String payload = http.getString();
  http.end();
  unsigned long apiMs = millis() - tApi0;

  Serial.print("[API] HTTP "); Serial.println(code);
  Serial.print("[API] body: "); Serial.println(payload);
#if METRICS
  Serial.print("[METRIK] api=user-by-fingerprint dur_ms="); Serial.println(apiMs);
#endif

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    outErrCode = "PARSE_ERR";
    return false;
  }

  if (code == 200) {
    outUserId = doc["data"]["user_id"] | 0;
    const char* name = doc["data"]["name"] | "";
    outName = String(name);
    if (outUserId > 0) lastApiOkMs = millis();
    return outUserId > 0;
  }

  const char* errCode = doc["error"]["code"] | doc["code"] | "UNKNOWN";
  outErrCode = String(errCode);
  return false;
}

bool apiCheckBalance(int userId, const String& pin, long& outBalance, String& outFormatted, String& outName, String& outErrCode) {
  if (!ensureWiFi()) {
    outErrCode = "NO_WIFI";
    return false;
  }

  StaticJsonDocument<128> reqDoc;
  reqDoc["user_id"] = userId;
  reqDoc["pin"] = pin;
  String body;
  serializeJson(reqDoc, body);

  HTTPClient http;
  String url = String(API_BASE_URL) + "/api/v1/terminal/check-balance";
  Serial.print("[API] POST ");
  Serial.println(url);

  http.begin(url);
  http.addHeader("X-Terminal-Key", TERMINAL_API_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.setTimeout(8000);

  unsigned long tApi0 = millis();
  int code = http.POST(body);
  String payload = http.getString();
  http.end();
  unsigned long apiMs = millis() - tApi0;

  Serial.print("[API] HTTP "); Serial.println(code);
  Serial.print("[API] body: "); Serial.println(payload);
#if METRICS
  Serial.print("[METRIK] api=check-balance dur_ms="); Serial.println(apiMs);
#endif

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    outErrCode = "PARSE_ERR";
    return false;
  }

  if (code == 200) {
    outBalance = doc["data"]["balance"] | 0;
    const char* fmt = doc["data"]["formatted"] | "";
    const char* nm = doc["data"]["user_name"] | "";
    outFormatted = String(fmt);
    outName = String(nm);
    lastApiOkMs = millis();
    return true;
  }

  const char* errCode = doc["error"]["code"] | doc["code"] | "UNKNOWN";
  outErrCode = String(errCode);
  return false;
}

void doCheckBalance() {
  Serial.println("[CekSaldo] Mulai");
  lcd.clear();
  lcd.print("Cek Saldo");
  lcd.setCursor(0, 1);
  lcd.print("Tempel Jari...");

  unsigned long start = millis();
  uint8_t scanResult = 0xFF;
#if METRICS
  unsigned long matchMs = 0;   // waktu pencocokan sensor: jari terdeteksi -> match (8.3)
#endif
  while (millis() - start < 15000) {
    scanResult = finger.getImage();
    if (scanResult == FINGERPRINT_OK) {
#if METRICS
      unsigned long tMatch0 = millis();
#endif
      if (finger.image2Tz() == FINGERPRINT_OK && finger.fingerSearch() == FINGERPRINT_OK) {
#if METRICS
        matchMs = millis() - tMatch0;
#endif
        break;
      }
      scanResult = 0xFF;
    }
    yield();
  }

  if (scanResult != FINGERPRINT_OK) {
    lcd.clear();
    lcd.print("Scan Gagal");
    lcd.setCursor(0, 1);
    lcd.print("Timeout");
    Serial.println("[CekSaldo] Scan timeout/gagal");
    beepFail();
    delay(2000);
    return;
  }

  if (finger.confidence < MIN_MATCH_SCORE) {
    lcd.clear(); lcd.print("Sidik Kurang");
    lcd.setCursor(0, 1); lcd.print("Yakin, Ulangi");
    Serial.print("[Verify] DITOLAK skor="); Serial.print(finger.confidence);
    Serial.print(" < "); Serial.println(MIN_MATCH_SCORE);
    beepFail(); delay(2000);
    return;
  }

  int fpId = finger.fingerID;
  Serial.print("[CekSaldo] FP match ID="); Serial.print(fpId);
  Serial.print(" conf="); Serial.println(finger.confidence);
#if METRICS
  Serial.print("[METRIK] tx=SALDO match_ms="); Serial.print(matchMs);
  Serial.print(" conf="); Serial.print(finger.confidence);
  Serial.print(" fp="); Serial.println(fpId);
#endif

  lcd.clear();
  lcd.print("Cek User...");
  lcd.setCursor(0, 1);
  lcd.print("FP:"); lcd.print(fpId);

  int userId = 0;
  String userName, errCode;
  if (!apiUserByFingerprint(fpId, userId, userName, errCode)) {
    lcd.clear();
    lcd.print("User Tidak ada");
    lcd.setCursor(0, 1);
    if (errCode == "NO_WIFI") lcd.print("WiFi putus");
    else lcd.print(errCode.substring(0, 16));
    Serial.print("[CekSaldo] Lookup gagal: "); Serial.println(errCode);
    beepFail();
    delay(2500);
    return;
  }

  Serial.print("[CekSaldo] User="); Serial.print(userName);
  Serial.print(" id="); Serial.println(userId);

  lcd.clear();
  lcd.print("Hi, ");
  lcd.print(userName.substring(0, 12));
  lcd.setCursor(0, 1);
  lcd.print("PIN: ____");

  String pin = getPinFromKeypad();
  if (pin.length() == 0) {
    lcd.clear();
    lcd.print("Dibatalkan");
    delay(1500);
    return;
  }

  lcd.clear();
  lcd.print("Memeriksa...");

  long balance = 0;
  String formatted, name;
  if (apiCheckBalance(userId, pin, balance, formatted, name, errCode)) {
    lcd.clear();
    lcd.print("Saldo:");
    lcd.setCursor(0, 1);
    lcd.print(formatted.substring(0, 16));
    Serial.print("[CekSaldo] Saldo="); Serial.println(formatted);
    beepOK();
    delay(4000);
  } else {
    lcd.clear();
    if (errCode == "INVALID_PIN") {
      lcd.print("PIN Salah");
    } else if (errCode == "NO_WIFI") {
      lcd.print("WiFi Putus");
    } else {
      lcd.print("Gagal:");
      lcd.setCursor(0, 1);
      lcd.print(errCode.substring(0, 16));
    }
    Serial.print("[CekSaldo] Gagal: "); Serial.println(errCode);
    beepFail();
    delay(2500);
  }
}

long getNumberFromKeypad(int maxDigits, long maxValue) {
  String input = "";
  Serial.print("[Input] Masukkan angka (max ");
  Serial.print(maxDigits); Serial.println(" digit), * confirm, # batal");
  while (true) {
    char key = keypad.getKey();
    if (key >= '0' && key <= '9') {
      if ((int)input.length() < maxDigits) {
        input += key;
        lcd.setCursor(0, 1);
        lcd.print("                ");
        lcd.setCursor(0, 1);
        lcd.print(input);
        beepOK();
      } else {
        beepFail();
      }
    } else if (key == '*') {
      if (input.length() > 0) {
        long val = input.toInt();
        if (val >= 1 && val <= maxValue) {
          beepOK();
          return val;
        }
        lcd.clear();
        lcd.print("Range: 1-");
        lcd.print(maxValue);
        beepFail();
        delay(2000);
        return -1;
      }
      beepFail();
    } else if (key == '#') {
      Serial.println("[Input] Dibatalkan user");
      beepFail();
      return -1;
    }
    yield();
  }
}

bool apiEnroll(int userId, int fingerprintId, const String& templateB64, String& outName, String& outErrCode) {
  if (!ensureWiFi()) {
    outErrCode = "NO_WIFI";
    return false;
  }

  DynamicJsonDocument reqDoc(2048);
  reqDoc["user_id"] = userId;
  reqDoc["fingerprint_id"] = fingerprintId;
  if (templateB64.length() > 0) {
    reqDoc["template"] = templateB64;
  }
  String body;
  serializeJson(reqDoc, body);

  HTTPClient http;
  String url = String(API_BASE_URL) + "/api/v1/terminal/enroll";
  Serial.print("[API] POST "); Serial.println(url);
  Serial.print("[API] body length: "); Serial.println(body.length());

  http.begin(url);
  http.addHeader("X-Terminal-Key", TERMINAL_API_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.setTimeout(15000);

  int code = http.POST(body);
  String payload = http.getString();
  http.end();

  Serial.print("[API] HTTP "); Serial.println(code);
  Serial.print("[API] body: "); Serial.println(payload);

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    outErrCode = "PARSE_ERR";
    return false;
  }

  if (code == 200 || code == 201) {
    const char* name = doc["data"]["name"] | "";
    outName = String(name);
    lastApiOkMs = millis();
    return true;
  }

  const char* errCode = doc["error"]["code"] | doc["code"] | "UNKNOWN";
  outErrCode = String(errCode);
  return false;
}

void doEnrollWithAPI() {
  Serial.println("[EnrollAPI] Mulai");

  lcd.clear();
  lcd.print("Enroll User");
  lcd.setCursor(0, 1);
  lcd.print("User ID:");
  long userId = getNumberFromKeypad(6, 999999);
  if (userId < 1) {
    lcd.clear();
    lcd.print("Dibatalkan");
    delay(1500);
    return;
  }

  long templateCountBefore = 0;
  finger.getTemplateCount();
  templateCountBefore = finger.templateCount;

  // Auto-alokasi slot kosong pertama (operator tidak perlu pilih manual).
  // Catatan multi-terminal: dalam model sync-from-server, fingerprint_id bersifat global.
  // findFreeSlot() lokal aman utk 1 terminal; utk banyak terminal sebaiknya server yang assign ID.
  int fpId = findFreeSlot();
  if (fpId < 0) {
    lcd.clear();
    lcd.print("Memori Penuh!");
    lcd.setCursor(0, 1);
    lcd.print("Hapus dulu/WIPE");
    Serial.println("[EnrollAPI] Kapasitas sensor penuh");
    beepFail();
    delay(3000);
    return;
  }

  lcd.clear();
  lcd.print("User ID: ");
  lcd.print(userId);
  lcd.setCursor(0, 1);
  lcd.print("Auto-slot: ");
  lcd.print(fpId);
  Serial.print("[EnrollAPI] userId="); Serial.print(userId);
  Serial.print(" auto-slot fingerprintId="); Serial.println(fpId);
  delay(1200);

  enrollFingerprint(fpId, true);

  finger.getTemplateCount();
  if (finger.templateCount <= templateCountBefore) {
    Serial.println("[EnrollAPI] AS608 storeModel gagal, skip API call");
    return;
  }

  lcd.clear();
  lcd.print("Daftar ke API");
  lcd.setCursor(0, 1);
  lcd.print("User: ");
  lcd.print(userId);

  String userName, errCode;
  String templateB64 = "";
  uint8_t tplBuf[768];
  uint16_t tplLen = 0;
  if (exportTemplate((uint8_t)fpId, tplBuf, sizeof(tplBuf), tplLen)) {
    templateB64 = bytesToBase64(tplBuf, tplLen);
    Serial.print("[EnrollAPI] Template exported, ");
    Serial.print(tplLen); Serial.print(" bytes -> base64 ");
    Serial.print(templateB64.length()); Serial.println(" chars");
  } else {
    Serial.println("[EnrollAPI] Template export gagal, lanjut tanpa template");
  }

  if (apiEnroll((int)userId, (int)fpId, templateB64, userName, errCode)) {
    lcd.clear();
    lcd.print("Sukses Enroll!");
    lcd.setCursor(0, 1);
    if (userName.length() > 0) {
      lcd.print(userName.substring(0, 16));
    } else {
      lcd.print("User ID: ");
      lcd.print(userId);
    }
    Serial.print("[EnrollAPI] Sukses, user=");
    Serial.println(userName);
    beepOK(); delay(100); beepOK();
    delay(3000);
  } else {
    Serial.print("[EnrollAPI] API gagal: "); Serial.println(errCode);
    Serial.println("[EnrollAPI] Rollback - hapus template dari sensor");
    finger.deleteModel(fpId);

    lcd.clear();
    if (errCode == "USER_NOT_FOUND") {
      lcd.print("User ID Tdk Ada");
    } else if (errCode == "ALREADY_ENROLLED") {
      lcd.print("User Sudah Daftar");
    } else if (errCode == "FINGERPRINT_TAKEN") {
      lcd.print("Slot FP Terpakai");
    } else if (errCode == "NO_WIFI") {
      lcd.print("WiFi Putus");
    } else {
      lcd.print("Gagal API:");
      lcd.setCursor(0, 1);
      lcd.print(errCode.substring(0, 16));
    }
    if (errCode != "ALREADY_ENROLLED" && errCode != "USER_NOT_FOUND" && errCode != "FINGERPRINT_TAKEN" && errCode != "NO_WIFI") {
      lcd.setCursor(0, 1);
      lcd.print(errCode.substring(0, 16));
    }
    beepFail();
    delay(3500);
  }
}

// =========================================================================
// AS608 Custom Protocol — UpChar / DownChar
// =========================================================================

#define AS608_HEADER_HI 0xEF
#define AS608_HEADER_LO 0x01
#define AS608_ADDR_BYTE 0xFF
#define AS608_PID_CMD   0x01
#define AS608_PID_DATA  0x02
#define AS608_PID_ACK   0x07
#define AS608_PID_END   0x08

bool as608WriteCommand(uint8_t code, const uint8_t* data, uint16_t dataLen) {
  uint16_t pktLen = 1 + dataLen + 2;  // code + data + checksum
  uint16_t sum = AS608_PID_CMD + ((pktLen >> 8) & 0xFF) + (pktLen & 0xFF) + code;

  mySerial.write((uint8_t)AS608_HEADER_HI);
  mySerial.write((uint8_t)AS608_HEADER_LO);
  for (int i = 0; i < 4; i++) mySerial.write((uint8_t)AS608_ADDR_BYTE);
  mySerial.write((uint8_t)AS608_PID_CMD);
  mySerial.write((uint8_t)((pktLen >> 8) & 0xFF));
  mySerial.write((uint8_t)(pktLen & 0xFF));
  mySerial.write(code);
  for (uint16_t i = 0; i < dataLen; i++) {
    mySerial.write(data[i]);
    sum += data[i];
  }
  mySerial.write((uint8_t)((sum >> 8) & 0xFF));
  mySerial.write((uint8_t)(sum & 0xFF));
  mySerial.flush();
  return true;
}

bool as608ReadPacket(uint8_t* outBuf, uint16_t maxLen, uint16_t& outDataLen, uint8_t& outPid, uint32_t timeoutMs) {
  uint32_t start = millis();
  uint8_t state = 0;
  uint16_t expectedDataLen = 0;
  uint16_t dataIdx = 0;
  outDataLen = 0;

  while (millis() - start < timeoutMs) {
    if (!mySerial.available()) {
      yield();
      continue;
    }
    uint8_t b = mySerial.read();

    switch (state) {
      case 0: if (b == AS608_HEADER_HI) state = 1; break;
      case 1: state = (b == AS608_HEADER_LO) ? 2 : 0; break;
      case 2: case 3: case 4: case 5: state++; break;
      case 6: outPid = b; state = 7; break;
      case 7: expectedDataLen = ((uint16_t)b) << 8; state = 8; break;
      case 8:
        expectedDataLen |= b;
        if (expectedDataLen >= 2) expectedDataLen -= 2;
        else expectedDataLen = 0;
        dataIdx = 0;
        state = (expectedDataLen == 0) ? 10 : 9;
        break;
      case 9:
        if (dataIdx < maxLen) outBuf[dataIdx] = b;
        dataIdx++;
        if (dataIdx >= expectedDataLen) state = 10;
        break;
      case 10: state = 11; break;  // checksum high (skip validate)
      case 11:
        outDataLen = (dataIdx < maxLen) ? dataIdx : maxLen;
        return true;
    }
  }
  Serial.print("[AS608] readPacket timeout at state=");
  Serial.println(state);
  return false;
}

bool exportTemplate(uint8_t slot, uint8_t* outBuf, uint16_t maxLen, uint16_t& outLen) {
  outLen = 0;
  Serial.print("[Export] slot="); Serial.println(slot);

  uint8_t p = finger.loadModel(slot);
  if (p != FINGERPRINT_OK) {
    Serial.print("[Export] loadModel gagal 0x"); Serial.println(p, HEX);
    return false;
  }

  uint8_t data[1] = { 0x01 };
  as608WriteCommand(0x08, data, 1);

  uint8_t ackBuf[8];
  uint16_t ackLen;
  uint8_t ackPid;
  if (!as608ReadPacket(ackBuf, sizeof(ackBuf), ackLen, ackPid, 3000)) {
    Serial.println("[Export] ACK timeout");
    return false;
  }
  if (ackPid != AS608_PID_ACK || ackLen < 1 || ackBuf[0] != 0x00) {
    Serial.print("[Export] ACK error pid=0x"); Serial.print(ackPid, HEX);
    Serial.print(" code=0x"); Serial.println(ackBuf[0], HEX);
    return false;
  }

  while (outLen < maxLen) {
    uint8_t pktBuf[256];
    uint16_t pktLen;
    uint8_t pid;
    if (!as608ReadPacket(pktBuf, sizeof(pktBuf), pktLen, pid, 3000)) {
      Serial.println("[Export] data packet timeout");
      return false;
    }
    uint16_t copyLen = (pktLen > (maxLen - outLen)) ? (maxLen - outLen) : pktLen;
    memcpy(outBuf + outLen, pktBuf, copyLen);
    outLen += copyLen;
    if (pid == AS608_PID_END) break;
  }

  Serial.print("[Export] OK, total "); Serial.print(outLen); Serial.println(" bytes");
  return outLen > 0;
}

bool importTemplate(uint8_t slot, const uint8_t* inBuf, uint16_t inLen) {
  Serial.print("[Import] slot="); Serial.print(slot);
  Serial.print(" len="); Serial.println(inLen);

  uint8_t data[1] = { 0x01 };
  as608WriteCommand(0x09, data, 1);

  uint8_t ackBuf[8];
  uint16_t ackLen;
  uint8_t ackPid;
  if (!as608ReadPacket(ackBuf, sizeof(ackBuf), ackLen, ackPid, 3000)) {
    Serial.println("[Import] ACK timeout");
    return false;
  }
  if (ackPid != AS608_PID_ACK || ackLen < 1 || ackBuf[0] != 0x00) {
    Serial.print("[Import] ACK error pid=0x"); Serial.print(ackPid, HEX);
    Serial.print(" code=0x"); Serial.println(ackBuf[0], HEX);
    return false;
  }

  const uint16_t CHUNK = 128;
  uint16_t sent = 0;
  while (sent < inLen) {
    uint16_t remain = inLen - sent;
    uint16_t chunkLen = (remain > CHUNK) ? CHUNK : remain;
    bool isLast = (sent + chunkLen) >= inLen;
    uint8_t pid = isLast ? AS608_PID_END : AS608_PID_DATA;
    uint16_t pktLen = chunkLen + 2;
    uint16_t sum = pid + ((pktLen >> 8) & 0xFF) + (pktLen & 0xFF);

    mySerial.write((uint8_t)AS608_HEADER_HI);
    mySerial.write((uint8_t)AS608_HEADER_LO);
    for (int i = 0; i < 4; i++) mySerial.write((uint8_t)AS608_ADDR_BYTE);
    mySerial.write(pid);
    mySerial.write((uint8_t)((pktLen >> 8) & 0xFF));
    mySerial.write((uint8_t)(pktLen & 0xFF));
    for (uint16_t i = 0; i < chunkLen; i++) {
      uint8_t b = inBuf[sent + i];
      mySerial.write(b);
      sum += b;
    }
    mySerial.write((uint8_t)((sum >> 8) & 0xFF));
    mySerial.write((uint8_t)(sum & 0xFF));
    mySerial.flush();
    sent += chunkLen;
    delay(5);
  }

  uint8_t p = finger.storeModel(slot);
  if (p != FINGERPRINT_OK) {
    Serial.print("[Import] storeModel gagal 0x"); Serial.println(p, HEX);
    return false;
  }
  Serial.print("[Import] OK, slot "); Serial.println(slot);
  return true;
}

String bytesToBase64(const uint8_t* bytes, size_t len) {
  size_t outBufSize = ((len + 2) / 3) * 4 + 1;
  char* buf = (char*)malloc(outBufSize);
  if (!buf) return String();
  size_t outLen = 0;
  int rc = mbedtls_base64_encode((unsigned char*)buf, outBufSize, &outLen, bytes, len);
  if (rc != 0) {
    free(buf);
    return String();
  }
  buf[outLen] = '\0';
  String s(buf);
  free(buf);
  return s;
}

bool base64ToBytes(const String& s, uint8_t* outBuf, size_t maxLen, size_t& outLen) {
  size_t actual = 0;
  int rc = mbedtls_base64_decode(outBuf, maxLen, &actual,
                                  (const unsigned char*)s.c_str(), s.length());
  if (rc != 0) {
    Serial.print("[base64] decode err rc="); Serial.println(rc);
    return false;
  }
  outLen = actual;
  return true;
}

String formatRupiah(long val) {
  if (val < 0) val = 0;
  String s = String(val);
  String out = "";
  int n = s.length();
  for (int i = 0; i < n; i++) {
    out += s.charAt(i);
    int posFromEnd = n - 1 - i;
    if (posFromEnd > 0 && posFromEnd % 3 == 0) out += '.';
  }
  return out;
}

long getAmountFromKeypad() {
  String input = "";
  Serial.println("[Amount] Input nominal, * confirm, # batal");
  while (true) {
    char key = keypad.getKey();
    if (key >= '0' && key <= '9') {
      if (input.length() < 7) {
        input += key;
        long val = input.toInt();
        lcd.setCursor(0, 1);
        lcd.print("                ");
        lcd.setCursor(0, 1);
        lcd.print("Rp ");
        lcd.print(formatRupiah(val));
        beepOK();
      } else {
        beepFail();
      }
    } else if (key == '*') {
      if (input.length() > 0) {
        long val = input.toInt();
        if (val >= 1000 && val <= 9999999) {
          beepOK();
          return val;
        }
        lcd.clear();
        lcd.print("Min Rp 1.000");
        lcd.setCursor(0, 1);
        lcd.print("Max Rp 9.999.999");
        beepFail();
        delay(2500);
        return -1;
      }
      beepFail();
    } else if (key == '#') {
      Serial.println("[Amount] Dibatalkan user");
      beepFail();
      return -1;
    }
    yield();
  }
}

bool apiPay(int userId, long amount, const String& pin, long& outBalanceAfter, String& outUserName, String& outErrCode) {
  if (!ensureWiFi()) {
    outErrCode = "NO_WIFI";
    return false;
  }

  StaticJsonDocument<160> reqDoc;
  reqDoc["user_id"] = userId;
  reqDoc["amount"] = amount;
  reqDoc["pin"] = pin;
  String body;
  serializeJson(reqDoc, body);

  HTTPClient http;
  String url = String(API_BASE_URL) + "/api/v1/terminal/pay";
  Serial.print("[API] POST "); Serial.println(url);
  Serial.print("[API] body: {\"user_id\":");
  Serial.print(userId); Serial.print(",\"amount\":"); Serial.print(amount);
  Serial.println(",\"pin\":\"****\"}");

  http.begin(url);
  http.addHeader("X-Terminal-Key", TERMINAL_API_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.setTimeout(10000);

  unsigned long tApi0 = millis();
  int code = http.POST(body);
  String payload = http.getString();
  http.end();
  unsigned long apiMs = millis() - tApi0;

  Serial.print("[API] HTTP "); Serial.println(code);
  Serial.print("[API] body: "); Serial.println(payload);
#if METRICS
  Serial.print("[METRIK] api=pay dur_ms="); Serial.println(apiMs);
#endif

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    outErrCode = "PARSE_ERR";
    return false;
  }

  if (code == 200 || code == 201) {
    outBalanceAfter = doc["data"]["balance_after"] | 0;
    const char* nm = doc["data"]["user_name"] | "";
    outUserName = String(nm);
    lastApiOkMs = millis();
    return true;
  }

  const char* errCode = doc["error"]["code"] | doc["code"] | "UNKNOWN";
  outErrCode = String(errCode);
  return false;
}

void doPayment() {
  Serial.println("[Bayar] Mulai");
  lcd.clear();
  lcd.print("Bayar - Nominal:");
  lcd.setCursor(0, 1);
  long amount = getAmountFromKeypad();
  if (amount < 1) {
    lcd.clear();
    lcd.print("Dibatalkan");
    delay(1500);
    return;
  }

  Serial.print("[Bayar] Amount: "); Serial.println(amount);

  lcd.clear();
  lcd.print("Bayar:");
  lcd.setCursor(0, 1);
  lcd.print("Rp "); lcd.print(formatRupiah(amount));
  delay(1500);

  lcd.clear();
  lcd.print("Tempel Jari...");
  lcd.setCursor(0, 1);
  lcd.print("Rp "); lcd.print(formatRupiah(amount));

  unsigned long start = millis();
  uint8_t scanResult = 0xFF;
#if METRICS
  unsigned long matchMs = 0;   // waktu pencocokan sensor: jari terdeteksi -> match (8.3)
#endif
  while (millis() - start < 15000) {
    scanResult = finger.getImage();
    if (scanResult == FINGERPRINT_OK) {
#if METRICS
      unsigned long tMatch0 = millis();
#endif
      if (finger.image2Tz() == FINGERPRINT_OK && finger.fingerSearch() == FINGERPRINT_OK) {
#if METRICS
        matchMs = millis() - tMatch0;
#endif
        break;
      }
      scanResult = 0xFF;
    }
    yield();
  }

  if (scanResult != FINGERPRINT_OK) {
    lcd.clear();
    lcd.print("Scan Gagal");
    lcd.setCursor(0, 1);
    lcd.print("Timeout");
    Serial.println("[Bayar] Scan timeout/gagal");
    beepFail();
    delay(2000);
    return;
  }

  if (finger.confidence < MIN_MATCH_SCORE) {
    lcd.clear(); lcd.print("Sidik Kurang");
    lcd.setCursor(0, 1); lcd.print("Yakin, Ulangi");
    Serial.print("[Verify] DITOLAK skor="); Serial.print(finger.confidence);
    Serial.print(" < "); Serial.println(MIN_MATCH_SCORE);
    beepFail(); delay(2000);
    return;
  }

  int fpId = finger.fingerID;
  Serial.print("[Bayar] FP match ID="); Serial.print(fpId);
  Serial.print(" conf="); Serial.println(finger.confidence);
#if METRICS
  Serial.print("[METRIK] tx=PAY match_ms="); Serial.print(matchMs);
  Serial.print(" conf="); Serial.print(finger.confidence);
  Serial.print(" fp="); Serial.println(fpId);
#endif

  lcd.clear();
  lcd.print("Cek User...");
  lcd.setCursor(0, 1);
  lcd.print("FP:"); lcd.print(fpId);

  int userId = 0;
  String userName, errCode;
  if (!apiUserByFingerprint(fpId, userId, userName, errCode)) {
    lcd.clear();
    lcd.print("User Tidak ada");
    lcd.setCursor(0, 1);
    if (errCode == "NO_WIFI") lcd.print("WiFi putus");
    else lcd.print(errCode.substring(0, 16));
    Serial.print("[Bayar] Lookup gagal: "); Serial.println(errCode);
    beepFail();
    delay(2500);
    return;
  }

  Serial.print("[Bayar] User="); Serial.print(userName);
  Serial.print(" id="); Serial.println(userId);

  lcd.clear();
  lcd.print("Hi, ");
  lcd.print(userName.substring(0, 12));
  lcd.setCursor(0, 1);
  lcd.print("PIN: ____");

  String pin = getPinFromKeypad();
  if (pin.length() == 0) {
    lcd.clear();
    lcd.print("Dibatalkan");
    delay(1500);
    return;
  }

  lcd.clear();
  lcd.print("Memproses...");
  lcd.setCursor(0, 1);
  lcd.print("Rp "); lcd.print(formatRupiah(amount));

  long balanceAfter = 0;
  String payUserName;
#if METRICS
  gPayTotal++;
#endif
  if (apiPay(userId, amount, pin, balanceAfter, payUserName, errCode)) {
#if METRICS
    gPaySuccess++;
    Serial.print("[KONEKSI] tx_sukses="); Serial.print(gPaySuccess);
    Serial.print("/"); Serial.print(gPayTotal);
    Serial.print(" reconnect_total="); Serial.println(gReconnectCount);
#endif
    lcd.clear();
    lcd.print("Sukses Bayar!");
    lcd.setCursor(0, 1);
    lcd.print("Sisa Rp ");
    lcd.print(formatRupiah(balanceAfter));
    Serial.print("[Bayar] Sukses, sisa="); Serial.println(balanceAfter);
    beepOK(); delay(100); beepOK();
    delay(4500);
  } else {
    lcd.clear();
    if (errCode == "INVALID_PIN") {
      lcd.print("PIN Salah");
    } else if (errCode == "INSUFFICIENT_BALANCE") {
      lcd.print("Saldo Kurang");
    } else if (errCode == "NO_WIFI") {
      lcd.print("WiFi Putus");
    } else {
      lcd.print("Gagal Bayar:");
      lcd.setCursor(0, 1);
      lcd.print(errCode.substring(0, 16));
    }
    Serial.print("[Bayar] Gagal: "); Serial.println(errCode);
    beepFail();
    delay(3000);
  }
}

int syncTemplatesFromAPI() {
  if (!ensureWiFi()) {
    Serial.println("[Sync] WiFi disconnect, skip");
    return -1;
  }

#if METRICS
  unsigned long tSync0 = millis();   // ukur durasi sinkronisasi template saat boot (8.4)
#endif
  HTTPClient http;
  String url = String(API_BASE_URL) + "/api/v1/terminal/templates";
  Serial.print("[Sync] GET "); Serial.println(url);

  http.begin(url);
  http.addHeader("X-Terminal-Key", TERMINAL_API_KEY);
  http.addHeader("Accept", "application/json");
  http.setTimeout(15000);

  int code = http.GET();
  if (code != 200) {
    Serial.print("[Sync] HTTP "); Serial.println(code);
    http.end();
    return -1;
  }

  String payload = http.getString();
  http.end();
  Serial.print("[Sync] payload bytes: "); Serial.println(payload.length());

  DynamicJsonDocument doc(32768);
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.print("[Sync] JSON parse err: "); Serial.println(err.c_str());
    return -1;
  }

  JsonArray templates = doc["data"]["templates"].as<JsonArray>();
  if (templates.isNull()) {
    Serial.println("[Sync] no templates array");
    return 0;
  }

  Serial.print("[Sync] API returned "); Serial.print(templates.size()); Serial.println(" templates");

  if ((int)templates.size() > (int)gSensorCapacity) {
    int over = (int)templates.size() - (int)gSensorCapacity;
    Serial.print("[Sync] PERINGATAN: template server > kapasitas ");
    Serial.print(gSensorCapacity); Serial.print(", "); Serial.print(over);
    Serial.println(" tidak akan termuat");
    lcd.clear();
    lcd.print("Server>Kapasitas");
    lcd.setCursor(0, 1);
    lcd.print(over); lcd.print(" user tdk muat");
    beepFail();
    delay(2500);
  }

  int synced = 0;
  int failed = 0;
  for (JsonObject tpl : templates) {
    int fpId = tpl["fingerprint_id"] | 0;
    const char* b64 = tpl["template"] | "";
    if (fpId < 1 || fpId > 200 || strlen(b64) == 0) {
      Serial.print("[Sync] skip invalid entry fp="); Serial.println(fpId);
      failed++;
      continue;
    }

    uint8_t tplBuf[768];
    size_t tplLen = 0;
    if (!base64ToBytes(String(b64), tplBuf, sizeof(tplBuf), tplLen)) {
      Serial.print("[Sync] base64 decode gagal fp="); Serial.println(fpId);
      failed++;
      continue;
    }

    finger.deleteModel(fpId);

    if (importTemplate((uint8_t)fpId, tplBuf, (uint16_t)tplLen)) {
      synced++;
    } else {
      failed++;
      Serial.print("[Sync] import gagal fp="); Serial.println(fpId);
    }
    yield();
  }

  finger.getTemplateCount();
  Serial.print("[Sync] selesai. synced="); Serial.print(synced);
  Serial.print(" failed="); Serial.print(failed);
  Serial.print(" total di sensor="); Serial.println(finger.templateCount);
#if METRICS
  Serial.print("[METRIK] sync_total_ms="); Serial.print(millis() - tSync0);
  Serial.print(" templates="); Serial.println(synced);
#endif

  if (failed > 0) {
    lcd.clear();
    lcd.print("Sync: "); lcd.print(synced); lcd.print(" ok");
    lcd.setCursor(0, 1);
    lcd.print(failed); lcd.print(" GAGAL muat");
    beepFail();
    delay(2500);
  }

  return synced;
}