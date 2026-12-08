# FallDetector Secure · Kelompok 7

Sketch utama membaca MPU6050 dan mempertahankan perintah /start, /subscribe, dan /unsubscribe. Saat jatuh terdeteksi, ESP32 mengenkripsi ID chat dan percepatan dengan ChaCha20-Poly1305, lalu menandatangani paket dengan Ed25519. Gateway di laptop hanya meneruskan notifikasi ke Telegram setelah tanda tangan dan tag berhasil diverifikasi. Konfirmasi gateway juga ditandatangani dan terikat pada nonce paket.

## Menjalankan kode utama

1. Ekstrak ZIP. Sambungkan laptop dan ESP32 ke Wi-Fi yang sama. Di Command Prompt Windows, jalankan `ipconfig` dan catat **IPv4 Address** pada adaptor Wi-Fi.
2. Buka Command Prompt di folder yang berisi `configure.py`. Jalankan tiga perintah berikut secara berurutan.

   ```bat
   py -m pip install -r requirements.txt
   py configure.py
   py gateway.py
   ```

   Saat diminta, isi IPv4 Wi-Fi laptop, SSID, password, dan token dari bot FallDetector yang sama. Chat ID startup opsional. Pertahankan jendela gateway tetap terbuka saat ESP32 digunakan.

3. Di Arduino IDE, gunakan pustaka **Crypto** yang menyediakan `ChaChaPoly.h` dan `Ed25519.h`, **UniversalTelegramBot**, dan **ArduinoJson**. Buka `FallDetector_Secure/FallDetector_Secure.ino`, pilih board ESP32 dan port yang sebelumnya digunakan, lalu upload. `configure.py` sudah menyiapkan `Secrets.h` di folder sketch.
4. Buka Serial Monitor pada **115200**. Gunakan bot yang sama dan ketik `/subscribe` bila akun belum terdaftar. Daftar langganan lama disimpan di namespace NVS yang sama. Saat perangkat mendeteksi jatuh, gateway meneruskan peringatan beserta nilai percepatan. Jika Windows Firewall memblokir koneksi, izinkan Python pada jaringan **Private** yang sedang dipakai. Port gateway adalah **8787**.

## Cara membaca log

| Log | Pengukuran |
| --- | --- |
| `KRIPTO ESP32` | Lama pemrosesan AEAD, lama penandatanganan Ed25519, dan ukuran paket. |
| `KRIPTO GATEWAY` | Lama verifikasi tanda tangan dan dekripsi beserta pemeriksaan tag. |
| `PENGIRIMAN AMAN` | Waktu komando gateway sampai konfirmasi terverifikasi dan snapshot heap. Waktu ini mencakup proses gateway dan Telegram. |
| `TELEGRAM` | Status API. 1 terkirim, 2 ditolak, 3 hasil belum pasti, 4 dapat dicoba ulang. |

Hop ESP32 ke gateway berjalan di LAN melalui HTTP dengan paket AEAD dan konfirmasi bertanda tangan pada lapisan aplikasi. Gateway memakai HTTPS saat memanggil Telegram. Peringatan yang sudah diteruskan gateway dikembalikan dengan status yang sama jika paket identik dikirim ulang. Database `deliveries-*.sqlite3` membuat catatan ini persisten, termasuk saat gateway restart.

Untuk berbagi kode, simpan `Secrets.h`, `gateway_config.json`, dan `deliveries-*.sqlite3` hanya di perangkat lokal. Jika IP laptop berubah, sesuaikan `FD_GATEWAY_URL` dan `bind_ip`. Untuk perangkat lain atau setelah NVS ESP32 dihapus, pindahkan konfigurasi lama ke cadangan, lalu jalankan kembali `configure.py` untuk membuat kunci baru. Satu paket konfigurasi ditujukan untuk satu ESP32 karena kunci dan counter nonce berpasangan.
