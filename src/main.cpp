#include <Arduino.h>
#include <Adafruit_Fingerprint.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include "MC_Keypad_I2C.h" 

// --- KONFIGURASI PIN & ALAMAT ---
#define LCD_ADDR     0x27 
#define KEYPAD_ADDR  0x21 
#define BUZZER_PIN   4   
#define I2C_SDA      21
#define I2C_SCL      22

LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);
KeypadI2C keypad(KEYPAD_ADDR);
HardwareSerial mySerial(2);
Adafruit_Fingerprint finger = Adafruit_Fingerprint(&mySerial);

bool lcdStatus = true;

// --- PROTOTIPE FUNGSI ---
void showMenuLCD();
void enrollFingerprint(int id);
uint8_t getFingerprintID();
int getIDFromKeypad();
void handleMenu(char key);
void toggleLCD();
void manageDatabase(); // Fungsi baru tombol C
void beepOK();    
void beepFail();  

void setup() {
  Serial.begin(115200);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW); 

  Wire.begin(I2C_SDA, I2C_SCL);
  keypad.begin();
  
  lcd.init();
  lcd.backlight();
  lcd.print("Sistem Ready");

  mySerial.begin(57600, SERIAL_8N1, 17, 16); 
  finger.begin(57600);

  if (finger.verifyPassword()) {
    beepOK(); 
  } else {
    beepFail();
  }

  delay(1000);
  showMenuLCD();
}

void loop() {
  char key = keypad.getKey();
  if (key) {
    if (key == 'D') {
      toggleLCD();
    } 
    else if (lcdStatus) {
      handleMenu(key);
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

void handleMenu(char key) {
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
    unsigned long start = millis();
    bool found = false;
    while (millis() - start < 10000) {
      if (getFingerprintID() == FINGERPRINT_OK) { found = true; break; }
      yield();
    }
    if (!found) { lcd.setCursor(0,1); lcd.print("Gagal/Timeout"); beepFail(); }
    delay(2000);
    showMenuLCD();
  }
  else if (key == 'C') {
    manageDatabase();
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
      input += key;
      lcd.setCursor(10, 0); // Posisi setelah teks "Hapus ID: " atau "ID: "
      lcd.print(input);
      beepOK();
    } 
    else if (key == '*') {
      if (input.length() > 0) { beepOK(); return input.toInt(); }
    } 
    else if (key == '#') { beepFail(); return -1; }
    yield();
  }
}

void enrollFingerprint(int id) {
  int p = -1;
  lcd.clear();
  lcd.print("ID: "); lcd.print(id);
  lcd.setCursor(0, 1);
  lcd.print("Tempel Jari");
  while ((p = finger.getImage()) != FINGERPRINT_OK) yield();
  finger.image2Tz(1);
  beepOK(); 
  lcd.clear();
  lcd.print("Lepas Jari");
  delay(1000);
  while (finger.getImage() != FINGERPRINT_NOFINGER) yield();
  lcd.clear();
  lcd.print("Tempel Lagi");
  while ((p = finger.getImage()) != FINGERPRINT_OK) yield();
  finger.image2Tz(2);
  if (finger.createModel() == FINGERPRINT_OK) {
    if (finger.storeModel(id) == FINGERPRINT_OK) {
      lcd.clear(); lcd.print("Sukses Simpan!");
      beepOK(); delay(100); beepOK(); 
    }
  } else {
    lcd.clear(); lcd.print("Gagal Simpan!");
    beepFail();
  }
  delay(2000);
}

uint8_t getFingerprintID() {
  uint8_t p = finger.getImage();
  if (p != FINGERPRINT_OK) return p;
  p = finger.image2Tz();
  if (p != FINGERPRINT_OK) return p;
  p = finger.fingerSearch();
  if (p == FINGERPRINT_OK) {
    lcd.setCursor(0, 1);
    lcd.print("ID: "); lcd.print(finger.fingerID);
    lcd.print(" Berhasil!");
    beepOK(); 
  }
  return p;
}

void showMenuLCD() {
  lcd.clear();
  lcd.print("A:Enrol B:Scan");
  lcd.setCursor(0, 1);
  lcd.print("C:Data  D:Layar");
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