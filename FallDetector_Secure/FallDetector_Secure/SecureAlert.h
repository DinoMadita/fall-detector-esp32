#pragma once

#include <Arduino.h>
#include <math.h>
#include <string.h>
#include <ChaChaPoly.h>
#include <Ed25519.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include "Secrets.h"

constexpr size_t FD_NONCE = 12;
constexpr size_t FD_HEADER = 4 + FD_NONCE;
constexpr size_t FD_DATA = 10;
constexpr size_t FD_TAG = 16;
constexpr size_t FD_SIGN = 64;
constexpr size_t FD_SIGNED = FD_HEADER + FD_DATA + FD_TAG;
constexpr size_t FD_PACKET = FD_SIGNED + FD_SIGN;
constexpr size_t FD_ACK_DATA = FD_HEADER + 1;
constexpr size_t FD_ACK = FD_ACK_DATA + FD_SIGN;

enum class StatusGateway : uint8_t {
  Terkirim = 1,
  Ditolak = 2,
  TidakPasti = 3,
  CobaLagi = 4
};

class SecureAlert {
 public:
  bool mulai() {
    if (!penyimpanan.begin("fall-crypto", false)) {
      return false;
    }
    nomor = penyimpanan.isKey("nonce")
        ? penyimpanan.getULong64("nonce", UINT64_MAX)
        : 0;
    if (nomor == UINT64_MAX) {
      penyimpanan.end();
      return false;
    }
    // Ed25519 sign() mengharuskan public key pasangan dari seed yang sama.
    Ed25519::derivePublicKey(kunciPublikEsp32, FD_ESP32_SEED);
    return true;
  }

  bool bentuk(uint8_t (&paket)[FD_PACKET], uint64_t chatId, float percepatanG) {
    // Satu pasangan kunci ChaCha–counter per ESP32. Simpan angka sebelum
    // memakai nonce supaya restart tidak mengulang angka yang pernah dipakai.
    if (nomor >= UINT64_MAX - 1) {
      return false;
    }
    const uint64_t berikutnya = nomor + 1;
    if (penyimpanan.putULong64("nonce", berikutnya) != sizeof(berikutnya)) {
      return false;
    }
    nomor = berikutnya;

    memcpy(paket, "FD01", 4);
    memset(paket + 4, 0, 4);
    tulisUint64(paket + 8, nomor);

    uint8_t plaintext[FD_DATA];
    tulisUint64(plaintext, chatId);
    const uint16_t centiG = static_cast<uint16_t>(lroundf(percepatanG * 100.0f));
    plaintext[8] = static_cast<uint8_t>(centiG >> 8);
    plaintext[9] = static_cast<uint8_t>(centiG);

    ChaChaPoly chacha;
    const unsigned long mulaiEnkripsi = micros();
    if (!chacha.setKey(FD_SHARED_KEY, sizeof(FD_SHARED_KEY)) ||
        !chacha.setIV(paket + 4, FD_NONCE)) {
      return false;
    }

    chacha.addAuthData(paket, FD_HEADER);
    chacha.encrypt(paket + FD_HEADER, plaintext, FD_DATA);
    chacha.computeTag(paket + FD_HEADER + FD_DATA, FD_TAG);
    const unsigned long enkripsiUs = micros() - mulaiEnkripsi;

    const unsigned long mulaiTanda = micros();
    Ed25519::sign(paket + FD_SIGNED, FD_ESP32_SEED, kunciPublikEsp32,
                  paket, FD_SIGNED);
    const unsigned long tandaUs = micros() - mulaiTanda;
    Serial.printf("KRIPTO ESP32 | enkripsi_us=%lu | tanda_us=%lu | paket_b=%u\n",
                  enkripsiUs, tandaUs, static_cast<unsigned>(FD_PACKET));
    return true;
  }

  StatusGateway kirim(uint8_t (&paket)[FD_PACKET]) {
    WiFiClient client;
    HTTPClient http;
    http.useHTTP10(true);
    http.setConnectTimeout(3500);
    http.setTimeout(10000);
    if (!http.begin(client, FD_GATEWAY_URL)) {
      return StatusGateway::CobaLagi;
    }
    http.addHeader("Content-Type", "application/octet-stream");
    const int kode = http.POST(paket, sizeof(paket));
    uint8_t ack[FD_ACK];
    const bool diterima =
        kode == 200 && http.getSize() == static_cast<int>(FD_ACK) &&
        http.getStream().readBytes(ack, sizeof(ack)) == sizeof(ack);
    http.end();

    if (!diterima || memcmp(ack, "FDA1", 4) != 0 ||
        memcmp(ack + 4, paket + 4, FD_NONCE) != 0 ||
        !Ed25519::verify(ack + FD_ACK_DATA, FD_GATEWAY_PUBLIC, ack, FD_ACK_DATA)) {
      Serial.printf("Gateway belum mengirim konfirmasi yang sah (HTTP %d).\n", kode);
      return StatusGateway::CobaLagi;
    }

    const uint8_t status = ack[FD_HEADER];
    if (status >= static_cast<uint8_t>(StatusGateway::Terkirim) &&
        status <= static_cast<uint8_t>(StatusGateway::CobaLagi)) {
      return static_cast<StatusGateway>(status);
    }
    return StatusGateway::CobaLagi;
  }

 private:
  static void tulisUint64(uint8_t* output, uint64_t data) {
    for (size_t i = 0; i < 8; i++) {
      output[i] = static_cast<uint8_t>(data >> (56 - 8 * i));
    }
  }

  Preferences penyimpanan;
  uint64_t nomor = 0;
  uint8_t kunciPublikEsp32[32] = {};
};
