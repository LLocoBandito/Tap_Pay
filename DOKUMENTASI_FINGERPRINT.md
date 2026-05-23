# Dokumentasi Sistem Fingerprint TapPay

Dokumen teknis untuk menjelaskan bagaimana sistem TapPay menangani data sidik jari (biometric) — penyimpanan, transmisi, keamanan, dan arsitektur.

## 1. Apa yang Disimpan?

**Bukan gambar sidik jari. Bukan hash kriptografi.** Yang disimpan adalah **minutiae template** (feature vector).

### Proses Feature Extraction

```
Raw fingerprint image (96×96 grayscale, ~96 KB)
        │
        │ Feature extraction oleh sensor
        ▼
Minutiae template (binary, ~512 bytes)
- 40-100 titik karakteristik
- Setiap titik: (x, y, sudut, type)
- type: ridge ending, bifurcation, dot, dll
```

### Kenapa Bukan Hash?

Hash kriptografi (MD5/SHA-256) memiliki **avalanche effect** — 1 bit berbeda menghasilkan hash 100% berbeda. Dua scan jari yang sama secara fisik selalu sedikit berbeda secara digital (tekanan, kelembapan, sudut, kotoran). Hash akan selalu beda → matching gagal.

Yang dibutuhkan: **fuzzy/similarity matching** berdasarkan kesamaan posisi minutiae setelah berbagai rotasi/translasi.

## 2. Arsitektur Dual Storage

```
┌─────────────────────────────────────────────────────────┐
│  PRIMARY: Sensor AS608 Internal Flash                   │
│  ──────────────────────────────────────                 │
│  Lokasi: chip flash kecil di dalam sensor               │
│  Kapasitas: 200 slot template (slot 1-200)              │
│  Format: 512 bytes binary per slot, proprietary AS608   │
│  Fungsi: matching real-time tanpa network               │
│  Persistent: data tetap saat power off                  │
└────────────────────────┬────────────────────────────────┘
                         │ Bidirectional sync via UART
                         │ (custom protocol UpChar/DownChar)
                         ▼
┌─────────────────────────────────────────────────────────┐
│  SECONDARY: MySQL Database (via Laravel API)            │
│  ──────────────────────────────────────                 │
│  Tabel: users                                           │
│  Kolom: fingerprint_template (TEXT)                     │
│  Format: base64 string, AES-256-CBC encrypted           │
│  Fungsi: backup + sinkronisasi multi-terminal           │
└─────────────────────────────────────────────────────────┘
```

## 3. Flow Lengkap

### A. ENROLL (Pendaftaran Sidik Jari Baru)

```
[Setup Awal]
- Admin generate terminal di Filament admin panel
- Dapat API key unik: tappay-terminal-001
- Simpan ke firmware ESP32 (include/secrets.h)

[Saat User Daftar]
1. User input user_id + slot via keypad ESP32
2. User tempel jari ke sensor → capture image 1
3. User lepas → tempel lagi → capture image 2
4. Sensor extract minutiae dari kedua image
5. Sensor merge jadi 1 template berkualitas (~512 bytes)
6. Sensor STORE ke flash slot N (perintah AS608 StoreModel)
7. ESP32 EXPORT template via custom AS608 protocol:
   - Send UpChar (0x08) command via UART
   - Receive 4 data packets × 128 bytes
   - Concatenate → 512 bytes binary
8. ESP32 encode binary → base64 (684 chars)
9. ESP32 POST /api/v1/terminal/enroll
   Headers: X-Terminal-Key: tappay-terminal-001
   Body: { user_id, fingerprint_id, template: "<base64>" }
10. Laravel API:
    - Validate input
    - Encrypt template (AES-256-CBC dengan APP_KEY)
    - INSERT ke users.fingerprint_template
11. Response sukses → LCD tampilkan "Sukses Enroll"
```

### B. AUTHENTICATION (Cek Saldo / Bayar)

```
1. User tempel jari ke sensor
2. Sensor scan + extract minutiae
3. fingerSearch() — bandingkan vs semua template di flash internal
4. Match (confidence > threshold) → return fingerprint_id (slot)
5. ESP32 GET /api/v1/terminal/user-by-fingerprint/{slot}
6. API resolve slot → user_id, name → response
7. LCD prompt input PIN 4-digit
8. User input PIN
9. ESP32 POST /pay atau /check-balance:
   Body: { user_id, amount, pin }
10. API verify PIN via bcrypt
11. API atomic transaction:
    - DB transaction begin
    - SELECT FOR UPDATE saldo
    - Update saldo
    - INSERT transaksi
    - Commit
12. Response success/fail → LCD tampilkan hasil
```

### C. BOOT SYNC (Multi-Terminal Capability)

```
1. ESP32 startup
2. WiFi connect
3. API ping → identifikasi terminal
4. GET /api/v1/terminal/templates (semua template di DB)
5. Laravel API:
   - Query users dengan is_enrolled=true
   - Auto-decrypt fingerprint_template via cast
   - Return JSON array {user_id, fingerprint_id, template}
6. ESP32 untuk tiap template:
   - base64 decode → 512 bytes binary
   - IMPORT ke sensor via DownChar:
     * Send DownChar (0x09) command
     * Send 4 data packets × 128 bytes
   - Sensor StoreModel ke slot yang sesuai
7. Hasil: sensor punya copy lengkap semua template dari DB
8. Sekarang sensor bisa match user yang enroll di terminal LAIN
```

## 4. Keamanan

| Aspek | Mekanisme | Lokasi Code |
|---|---|---|
| **Non-reversibility template** | Minutiae adalah lossy abstraction — tidak bisa dikembalikan jadi image asli | Hardware feature sensor AS608 |
| **Encryption at rest** | Laravel `encrypted` cast: AES-256-CBC dengan key dari APP_KEY | `app/Models/User.php` (casts method) |
| **Terminal authentication** | API key statis per terminal di header `X-Terminal-Key` | `app/Http/Middleware/AuthenticateTerminal.php` |
| **PIN double-factor** | Walau fingerprint match, transaksi butuh PIN 4-digit (bcrypt hashed) | `app/Actions/TapPay/ProcessTerminalPayment.php` |
| **Atomic transaction** | DB transaction + `lockForUpdate()` prevent race condition | `ProcessTerminalPayment.php` |
| **Audit trail** | Setiap payment tercatat immutable di tabel `transactions` | Migration `create_transactions_table` |

## 5. Compliance & Standar

- **GDPR Article 9 / UU Pelindungan Data Pribadi RI**: Data biometric kategori sensitif → wajib enkripsi + persetujuan eksplisit user
- **ISO/IEC 19794-2**: Standar internasional format minutiae template (AS608 pakai format proprietary, secara konsep selaras)
- **Best practice fintech**: Multi-factor (biometric + PIN), audit trail, encrypted storage

## 6. Limitations untuk Production

| Aspek | Status Saat Ini | Yang Diperlukan untuk Production |
|---|---|---|
| Transport security | HTTP (plaintext) | HTTPS dengan TLS cert valid (Let's Encrypt minimum) |
| Multi-finger per user | 1:1 (satu user = satu jari) | Refactor ke 1:N dengan tabel `user_fingerprints` |
| Sensor compatibility | AS608 only | Template format proprietary — tidak portable ke vendor lain |
| Liveness detection | Tidak ada | Butuh sensor grade higher yang detect silicon/foto fake |
| Rate limiting | Tidak ada | Tambah middleware rate limit per terminal |
| Monitoring | Tidak ada | Sentry/Bugsnag untuk error tracking, Grafana untuk metrics |

## 7. Stack Teknologi

### Backend (TapPay API)
- **Framework**: Laravel 13 + PHP 8.4
- **Database**: MySQL
- **Auth library**: Laravel Sanctum (untuk mobile), middleware custom (untuk terminal)
- **Admin UI**: Filament 5
- **Encryption**: AES-256-CBC via Laravel encrypted cast

### Firmware (ESP32 Terminal)
- **MCU**: ESP32 DevKit V1 (dual-core 240MHz, WiFi/BT)
- **Framework**: Arduino via PlatformIO
- **Sensor fingerprint**: AS608 / R307 (komunikasi UART 57600 baud)
- **Display**: LCD 16×2 I2C
- **Input**: Keypad 4×4 I2C
- **Libraries**: Adafruit_Fingerprint, ArduinoJson, HTTPClient, mbedtls (base64)
- **Custom code**: AS608 UpChar/DownChar protocol (Adafruit lib tidak expose)

## 8. File Penting untuk Audit Code

### Backend (`/Users/imadegautama/Documents/codes/tappay-api`)
- `database/migrations/2026_05_21_120000_add_fingerprint_template_to_users.php` — schema biometric storage
- `app/Models/User.php` — model + encryption cast
- `app/Http/Controllers/Api/V1/TerminalController.php` — endpoint terminal (ping, enroll, templates, pay, check-balance, user-by-fingerprint)
- `app/Actions/TapPay/EnrollFingerprint.php` — business logic enroll
- `app/Actions/TapPay/ProcessTerminalPayment.php` — payment logic (atomic transaction)
- `app/Http/Middleware/AuthenticateTerminal.php` — terminal API key validation
- `routes/api.php` — API routing

### Firmware (`/Users/imadegautama/Documents/espastungkara/Tap_Pay`)
- `src/main.cpp` — semua logic ESP32 (single file)
  - Function `exportTemplate()`, `importTemplate()`: custom AS608 protocol
  - Function `syncTemplatesFromAPI()`: boot sync
  - Function `as608WriteCommand()`, `as608ReadPacket()`: low-level UART
  - Function `doEnrollWithAPI()`, `doCheckBalance()`, `doPayment()`: business flows
- `include/secrets.h`: kredensial (gitignored)
- `platformio.ini`: dependencies + board config
