#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <math.h>
#include <time.h>
#include "SecureAlert.h"


const uint8_t ALAMAT_SENSOR = 0x68;
const uint8_t REG_ID = 0x75;
const uint8_t REG_DAYA = 0x6B;
const uint8_t REG_RENTANG_AKSEL = 0x1C;
const uint8_t REG_DATA_AKSEL = 0x3B;
const uint8_t RENTANG_8G = 0x10;
const float SKALA_8G = 4096.0f;

const float AMBANG_JATUH_G = 2.5f;
const unsigned long INTERVAL_BACA_MS = 20;
const unsigned long JEDA_KIRIM_MS = 10000;
const unsigned long INTERVAL_CEK_BOT_MS = 1500;
const time_t WAKTU_MINIMUM_VALID = 1700000000;

const size_t MAKS_PELANGGAN = 32;
const uint8_t MAKS_UPAYA_KIRIM = 3;
const char* KUNCI_PELANGGAN = "chat_ids";

WiFiClientSecure securedClient;
UniversalTelegramBot bot(BOT_TOKEN, securedClient);
QueueHandle_t antreanDeteksi = nullptr;
SecureAlert pengirimAman;

struct PenerimaPeringatan {
  uint64_t chatId;
  uint8_t upaya;
  bool paketSiap;
  uint8_t paket[FD_PACKET];
};

// Daftar pelanggan dan antrean kirim hanya diakses oleh task Telegram.
Preferences preferensi;
uint64_t pelanggan[MAKS_PELANGGAN] = {};
PenerimaPeringatan antrean[MAKS_PELANGGAN] = {};

bool tulisRegister(uint8_t reg, uint8_t nilai) {
  Wire.beginTransmission(ALAMAT_SENSOR);
  Wire.write(reg);
  Wire.write(nilai);
  return Wire.endTransmission() == 0;
}

bool bacaRegister(uint8_t reg, uint8_t* data, size_t jumlah) {
  Wire.beginTransmission(ALAMAT_SENSOR);
  Wire.write(reg);

  if (Wire.endTransmission(false) != 0 ||
      Wire.requestFrom(ALAMAT_SENSOR, jumlah) != jumlah) {
    return false;
  }

  for (size_t i = 0; i < jumlah; i++) {
    data[i] = Wire.read();
  }

  return true;
}

float konversiKeG(uint8_t byteAtas, uint8_t byteBawah) {
  const int16_t mentah =
      static_cast<int16_t>((uint16_t(byteAtas) << 8) | byteBawah);
  return mentah / SKALA_8G;
}

uint64_t bacaChatId(const String& teks) {
  // Telegram menggunakan hingga 52 bit untuk ID chat.
  if (teks.length() == 0 || teks.length() > 16) {
    return 0;
  }

  uint64_t id = 0;
  for (size_t i = 0; i < teks.length(); i++) {
    if (teks[i] < '0' || teks[i] > '9') {
      return 0;
    }
    id = id * 10 + (teks[i] - '0');
  }

  return id < (1ULL << 52) ? id : 0;
}

size_t cariSlot(uint64_t chatId) {
  for (size_t i = 0; i < MAKS_PELANGGAN; i++) {
    if (pelanggan[i] == chatId) {
      return i;
    }
  }
  return MAKS_PELANGGAN;
}

bool muatPelanggan() {
  if (!preferensi.begin("fall-bot", false)) {
    return false;
  }
  if (!preferensi.isKey(KUNCI_PELANGGAN)) {
    return true;
  }

  if (preferensi.getBytes(KUNCI_PELANGGAN, pelanggan, sizeof(pelanggan)) !=
      sizeof(pelanggan)) {
    preferensi.end();
    return false;
  }
  return true;
}

bool simpanSlot(size_t slot, uint64_t chatId) {
  const uint64_t sebelumnya = pelanggan[slot];
  pelanggan[slot] = chatId;
  if (preferensi.putBytes(KUNCI_PELANGGAN, pelanggan, sizeof(pelanggan)) ==
      sizeof(pelanggan)) {
    return true;
  }

  pelanggan[slot] = sebelumnya;
  return false;
}

const char* tanganiPerintah(const String& perintah, uint64_t chatId,
                            bool penyimpananSiap) {
  if (perintah == "/start" || perintah.startsWith("/start ")) {
    return "FallDetector siap. Ketik /subscribe untuk menerima peringatan "
           "atau /unsubscribe untuk berhenti.";
  }
  if (perintah != "/subscribe" && perintah != "/unsubscribe") {
    return nullptr;
  }
  if (!penyimpananSiap) {
    return "Penyimpanan langganan sedang tidak tersedia.";
  }

  const size_t slot = cariSlot(chatId);
  if (perintah == "/subscribe") {
    if (slot != MAKS_PELANGGAN) {
      return "Langganan kamu sudah aktif.";
    }

    const size_t slotKosong = cariSlot(0);
    if (slotKosong == MAKS_PELANGGAN) {
      return "Daftar pelanggan penuh. Langganan belum aktif.";
    }
    if (!simpanSlot(slotKosong, chatId)) {
      return "Langganan gagal disimpan. Coba lagi.";
    }
    return "Langganan aktif. Kamu akan menerima peringatan jatuh.";
  }

  if (slot == MAKS_PELANGGAN) {
    return "Kamu belum berlangganan.";
  }
  if (!simpanSlot(slot, 0)) {
    return "Gagal berhenti berlangganan. Coba lagi.";
  }
  antrean[slot] = {};
  return "Langganan dihentikan.";
}

void cekPerintahTelegram(bool penyimpananSiap) {
  const int jumlahPesan = bot.getUpdates(bot.last_message_received + 1);
  for (int i = 0; i < jumlahPesan; i++) {
    const telegramMessage& pesan = bot.messages[i];
    // ID pengirim sama dengan ID chat pada percakapan pribadi.
    if (pesan.type != "message" || pesan.chat_id != pesan.from_id) {
      continue;
    }

    const uint64_t chatId = bacaChatId(pesan.chat_id);
    if (chatId == 0) {
      continue;
    }

    String perintah = pesan.text;
    perintah.trim();
    const char* balasan = tanganiPerintah(perintah, chatId, penyimpananSiap);
    if (balasan != nullptr) {
      bot.sendMessage(pesan.chat_id, balasan, "");
    }
  }
}

bool siapkanPeringatan() {
  bool adaPenerima = false;
  for (size_t i = 0; i < MAKS_PELANGGAN; i++) {
    antrean[i] = {};
    antrean[i].chatId = pelanggan[i];
    adaPenerima = adaPenerima || pelanggan[i] != 0;
  }
  return adaPenerima;
}

bool kirimPutaranPeringatan(float percepatanG) {
  bool perluUlang = false;
  for (PenerimaPeringatan& penerima : antrean) {
    if (penerima.chatId == 0) {
      continue;
    }
    if (WiFi.status() != WL_CONNECTED) {
      return true;
    }

    penerima.upaya++;
    const uint32_t heapAwal = ESP.getFreeHeap();
    if (!penerima.paketSiap) {
      penerima.paketSiap =
          pengirimAman.bentuk(penerima.paket, penerima.chatId, percepatanG);
      if (!penerima.paketSiap) {
        Serial.println("Paket kriptografi gagal dibuat.");
        penerima = {};
        continue;
      }
    }

    // Percobaan ulang memakai paket identik. Gateway mengenali nonce tersebut.
    const unsigned long mulai = micros();
    const StatusGateway status = pengirimAman.kirim(penerima.paket);
    const unsigned long durasiUs = micros() - mulai;
    const uint32_t heapAkhir = ESP.getFreeHeap();
    Serial.printf("PENGIRIMAN AMAN | status=%u | upaya=%u | gateway_ms=%.3f"
                  " | heap_awal=%lu | heap_akhir=%lu\n",
                  static_cast<unsigned>(status),
                  static_cast<unsigned>(penerima.upaya),
                  durasiUs / 1000.0, static_cast<unsigned long>(heapAwal),
                  static_cast<unsigned long>(heapAkhir));

    if (status == StatusGateway::Terkirim) {
      penerima = {};
      Serial.println("Peringatan sudah diterima API Telegram.");
    } else if (status == StatusGateway::TidakPasti) {
      penerima = {};
      Serial.println("Status Telegram belum pasti. Periksa chat pada perangkat.");
    } else if (status == StatusGateway::Ditolak ||
               penerima.upaya >= MAKS_UPAYA_KIRIM) {
      penerima = {};
      Serial.println("Pengiriman peringatan gagal.");
    } else {
      perluUlang = true;
      Serial.println("Pengiriman akan dicoba lagi.");
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return perluUlang;
}

void jalankanTelegram(void*) {
  const bool keamananSiap = pengirimAman.mulai();
  if (!keamananSiap) {
    Serial.println("Penyimpanan nonce gagal dibuka.");
  }
  const bool penyimpananSiap = muatPelanggan();
  if (!penyimpananSiap) {
    Serial.println("Gagal membuka atau membaca daftar pelanggan.");
  }

  bot.maxMessageLength = 8192;
  unsigned long terakhirCekBot = millis() - INTERVAL_CEK_BOT_MS;
  unsigned long terakhirKirim = millis() - JEDA_KIRIM_MS;
  bool sinkronisasiDimulai = false;
  bool pesanAwalDicoba = false;
  bool adaKirimanTertunda = false;
  float percepatanTertunda = 0.0f;

  while (true) {
    const bool wifiTerhubung = WiFi.status() == WL_CONNECTED;
    if (wifiTerhubung && !sinkronisasiDimulai) {
      configTime(0, 0, "pool.ntp.org", "time.google.com");
      sinkronisasiDimulai = true;
      Serial.println("Wi-Fi terhubung. Menunggu sinkronisasi waktu.");
    }

    if (wifiTerhubung && time(nullptr) >= WAKTU_MINIMUM_VALID) {
      if (!pesanAwalDicoba && CHAT_ID_PEMILIK[0] != '\0') {
        pesanAwalDicoba = true;
        const bool terkirim = bot.sendMessage(
            CHAT_ID_PEMILIK, "ESP32 aktif. Fall detector siap.", "");
        Serial.println(terkirim ? "Pesan awal terkirim." : "Pesan awal gagal.");
      }

      if (millis() - terakhirCekBot >= INTERVAL_CEK_BOT_MS) {
        terakhirCekBot = millis();
        cekPerintahTelegram(penyimpananSiap);
      }

      if (millis() - terakhirKirim >= JEDA_KIRIM_MS) {
        // Selama offline atau jeda kirim, beberapa deteksi dikumpulkan
        // menjadi satu peringatan tertunda, seperti pada sketch awal.
        if (!adaKirimanTertunda &&
            xQueueReceive(antreanDeteksi, &percepatanTertunda, 0) == pdTRUE) {
          adaKirimanTertunda = keamananSiap && penyimpananSiap && siapkanPeringatan();
          if (!adaKirimanTertunda) {
            Serial.println("Peringatan belum dikirim. Periksa penyimpanan nonce dan daftar pelanggan.");
          }
        }
        if (adaKirimanTertunda) {
          terakhirKirim = millis();
          adaKirimanTertunda = kirimPutaranPeringatan(percepatanTertunda);
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);  // SDA, SCL
  Wire.setClock(100000);
  delay(200);

  uint8_t idChip = 0;
  if (!bacaRegister(REG_ID, &idChip, 1) ||
      (idChip != 0x74 && idChip != 0x68) ||
      !tulisRegister(REG_DAYA, 0x01)) {
    Serial.printf("Sensor gagal disiapkan. ID terbaca: 0x%02X\n", idChip);
    while (true) {
      delay(1000);
    }
  }

  delay(100);
  uint8_t rentang = 0;
  if (!tulisRegister(REG_RENTANG_AKSEL, RENTANG_8G) ||
      !bacaRegister(REG_RENTANG_AKSEL, &rentang, 1) ||
      (rentang & 0x18) != RENTANG_8G) {
    Serial.println("Gagal mengatur akselerometer ke rentang +/-8 g.");
    while (true) {
      delay(1000);
    }
  }

  Serial.printf("Sensor siap. ID: 0x%02X\n", idChip);

  securedClient.setCACert(TELEGRAM_CERTIFICATE_ROOT);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.println("Menghubungkan ESP32 ke Wi-Fi...");

  antreanDeteksi = xQueueCreate(1, sizeof(float));
  if (antreanDeteksi == nullptr) {
    Serial.println("Gagal membuat antrean deteksi.");
    return;
  }
  if (xTaskCreate(jalankanTelegram, "telegram", 12288, nullptr, 1,
                  nullptr) != pdPASS) {
    vQueueDelete(antreanDeteksi);
    antreanDeteksi = nullptr;
    Serial.println("Gagal menjalankan task Telegram.");
  }
}

void loop() {
  static unsigned long terakhirBaca = 0;
  static unsigned long terakhirCetak = 0;
  static bool diAtasAmbangSebelumnya = false;

  const unsigned long sekarang = millis();
  if (sekarang - terakhirBaca >= INTERVAL_BACA_MS) {
    terakhirBaca = sekarang;

    const bool waktunyaCetak = sekarang - terakhirCetak >= 250;
    if (waktunyaCetak) {
      terakhirCetak = sekarang;
    }

    uint8_t data[6];
    if (bacaRegister(REG_DATA_AKSEL, data, sizeof(data))) {
      const float x = konversiKeG(data[0], data[1]);
      const float y = konversiKeG(data[2], data[3]);
      const float z = konversiKeG(data[4], data[5]);
      const float totalG = sqrtf(x * x + y * y + z * z);

      if (waktunyaCetak) {
        Serial.printf("X %.2f | Y %.2f | Z %.2f | Total %.2f g\n",
                      x, y, z, totalG);
      }

      const bool diAtasAmbang = totalG >= AMBANG_JATUH_G;
      if (diAtasAmbang && !diAtasAmbangSebelumnya) {
        Serial.printf("Indikasi jatuh terdeteksi: %.2f g\n", totalG);
        if (antreanDeteksi != nullptr) {
          xQueueOverwrite(antreanDeteksi, &totalG);
        }
      }
      diAtasAmbangSebelumnya = diAtasAmbang;
    } else if (waktunyaCetak) {
      Serial.println("Gagal membaca data akselerometer.");
    }
  }

  delay(1);
}
