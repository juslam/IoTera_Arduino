#ifndef IOTERA_DEVICE_H
#define IOTERA_DEVICE_H

#include <Arduino.h>
#if defined(ESP32)
  #include <WiFi.h>
#elif defined(ESP8266)
  #include <ESP8266WiFi.h>
#endif
#include <FirebaseClient.h>
#include <FirebaseJson.h>
#include <WiFiClientSecure.h>

// Callback function type untuk menangani pesan/perintah yang masuk dari Aplikasi
typedef void (*CommandCallback)(String topic, String payload);

class IoTeraDevice {
  public:
    IoTeraDevice();
    
    // Inisialisasi koneksi WiFi dan Firebase (NON-BLOCKING: langsung return,
    // koneksi ditunggu/di-retry di dalam loop() agar proses user tetap jalan)
    void begin(const char* ssid, const char* password, const char* deviceKey);

    // Status koneksi WiFi, bisa dipakai user untuk fallback (misal AP-Portal)
    bool isConnected();
    // Helper blocking opsional bila user memang butuh menunggu (dengan yield)
    bool waitForConnect(unsigned long timeoutMs);
    
    // Harus dipanggil di dalam fungsi void loop() Arduino
    void loop();
    
    // Mengirim data sensor ke Dashboard Aplikasi
    void sendSensorData(String topic, String value);
    
    // Mengirim status pin (misal: status tombol ON/OFF) ke Dashboard Aplikasi
    void sendPinState(String pin, String value);

    // Mendaftarkan fungsi untuk menangani aksi tombol/slider dari Aplikasi
    void setCommandCallback(CommandCallback callback);

    // Helper untuk mem-parsing nilai spesifik dari string JSON menggunakan path
    String parseJson(String jsonString, String path);

  private:
    String _deviceKey;
    String _ssid;
    String _password;
    static CommandCallback _cmdCallback;
    static bool _streamStarted;
    static unsigned long _lastStreamEvent;
    static unsigned long _lastSubscribeAttempt;
    static unsigned long _lastErrorReport;
    static uint8_t _streamErrorCount;
    static bool _streamError;
    static bool _pendingErrorReport;
    static bool _ignoreNextCancel;
    static String _lastStreamErrorMsg;
    // --- Diagnostik anti "mati setelah 24 jam" (tanpa error) ---
    // Counter ini yang menjawab "mengapa": bukan sekadar error terakhir,
    // tapi riwayat hidup stream: berapa kali subscribe, berapa sync/dump
    // diterima, berapa perintah masuk, berapa cancel diabaikan, dsb.
    static uint16_t _subscribeCount;
    static uint16_t _syncCount;
    static uint16_t _cmdCount;
    static uint16_t _cancelIgnoredCount;
    static uint16_t _wifiDropCount;
    static unsigned long _lastSyncMillis;
    static unsigned long _lastCmdMillis;
    static String _lastCmdTopic;
    static unsigned long _lastDiagReport;
    static bool _pendingDiagReport;
    static unsigned long _bootMillis;
    // --- Polling perintah berkala (tahan 24 jam+) ---
    // Cara yang sama seperti heartbeat/diag: GET berkala ke
    // /configurations/<key>/states, bandingkan dengan hasil sebelumnya,
    // dispatch hanya key yang berubah via _cmdCallback.
    // Stream tetap jadi jalur utama (real-time); polling jadi jaring pengaman
    // saat stream mati diam-diam (NAT/router bunuh koneksi idle tanpa error).
    static unsigned long _lastPollAttempt;
    static bool _pollInFlight;
    static String _lastPollJson;
    static uint16_t _pollCount;
    static uint16_t _pollCmdCount;
    static String _lastPollErrorMsg;
    // --- Polling sebagai penjamin stream ---
    // Poll tahu full snapshot; stream hanya kirim event per-key.
    // Kalau poll menemukan perubahan yang TIDAK baru saja diantar stream,
    // berarti stream miss -> paksa subscribe ulang + hitung miss.
    // Dedup: catat perintah terakhir via stream agar poll tidak ganda.
    static uint16_t _streamMissCount;
    static String _lastStreamCmdTopic;
    static String _lastStreamCmdValue;
    static unsigned long _lastStreamCmdMillis;
    // --- Resubscribe dua fase (fix FirebaseClient v1.1.8) ---
    // Bug: stopAsync(uid) + get(uid) rapat dalam satu iterasi membuat task
    // baru ikut tercancel (diperbaiki upstream di v1.4.0). Fase 1: stop saja,
    // Fase 2 (min 1.5 dtk kemudian): get baru. _consecNoSync menghitung
    // kegagalan beruntun untuk hard-reset TLS / restart darurat.
    static bool _streamStopPending;
    static unsigned long _streamStopMillis;
    static uint8_t _consecNoSync;
    unsigned long _lastHeartbeat;
    unsigned long _lastWifiAttempt;
    void _sendHeartbeat();
    void _reportPendingStreamError();
    void _reportDiagnostics(bool force = false);

    WiFiClientSecure ssl_client;
    WiFiClientSecure stream_ssl_client;
    WiFiClientSecure poll_ssl_client;
    DefaultNetwork network;
    AsyncClientClass aClient;
    AsyncClientClass streamClient;
    AsyncClientClass pollClient;
    
    FirebaseApp app;
    RealtimeDatabase Database;
    UserAuth user_auth;
    
    static void streamCallback(AsyncResult &aResult);
    static void pollCallback(AsyncResult &aResult);
    static String _jsonDataToString(FirebaseJsonData &d);
    static String _stripPinPrefix(const String &t);
    static int _extractTopKeys(const String &json, String *keys, int maxKeys);
    void _requestPoll();
};

#endif
