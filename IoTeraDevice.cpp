#include "IoTeraDevice.h"

CommandCallback IoTeraDevice::_cmdCallback = nullptr;
bool IoTeraDevice::_streamStarted = false;
unsigned long IoTeraDevice::_lastStreamEvent = 0;
unsigned long IoTeraDevice::_lastSubscribeAttempt = 0;
unsigned long IoTeraDevice::_lastErrorReport = 0;
uint8_t IoTeraDevice::_streamErrorCount = 0;
bool IoTeraDevice::_streamError = false;
bool IoTeraDevice::_pendingErrorReport = false;
bool IoTeraDevice::_ignoreNextCancel = false;
String IoTeraDevice::_lastStreamErrorMsg = "";
uint16_t IoTeraDevice::_subscribeCount = 0;
uint16_t IoTeraDevice::_syncCount = 0;
uint16_t IoTeraDevice::_cmdCount = 0;
uint16_t IoTeraDevice::_cancelIgnoredCount = 0;
uint16_t IoTeraDevice::_wifiDropCount = 0;
unsigned long IoTeraDevice::_lastSyncMillis = 0;
unsigned long IoTeraDevice::_lastCmdMillis = 0;
String IoTeraDevice::_lastCmdTopic = "-";
unsigned long IoTeraDevice::_lastDiagReport = 0;
bool IoTeraDevice::_pendingDiagReport = false;
unsigned long IoTeraDevice::_bootMillis = 0;
unsigned long IoTeraDevice::_lastPollAttempt = 0;
bool IoTeraDevice::_pollInFlight = false;
String IoTeraDevice::_lastPollJson = "";
uint16_t IoTeraDevice::_pollCount = 0;
uint16_t IoTeraDevice::_pollCmdCount = 0;
String IoTeraDevice::_lastPollErrorMsg = "";
uint16_t IoTeraDevice::_streamMissCount = 0;
String IoTeraDevice::_lastStreamCmdTopic = "";
String IoTeraDevice::_lastStreamCmdValue = "";
unsigned long IoTeraDevice::_lastStreamCmdMillis = 0;
bool IoTeraDevice::_streamStopPending = false;
unsigned long IoTeraDevice::_streamStopMillis = 0;
uint8_t IoTeraDevice::_consecNoSync = 0;

IoTeraDevice::IoTeraDevice() : 
    aClient(ssl_client, getNetwork(network)),
    streamClient(stream_ssl_client, getNetwork(network)),
    pollClient(poll_ssl_client, getNetwork(network)),
    user_auth("AIzaSyAEBVcrMZ4V7nyAF5xtAgCtCsrncdAuoD0", "mesin@iotera.com", "mesin12345") {
    _lastHeartbeat = 0;
    _lastWifiAttempt = 0;
}

void IoTeraDevice::begin(const char* ssid, const char* password, const char* deviceKey) {
    _deviceKey = String(deviceKey);
    _ssid = String(ssid);
    _password = String(password);
    _bootMillis = millis();

    // Cek dependensi otomatis saat kompilasi/upload: gagalkan dengan pesan jelas
    // bila FirebaseClient belum terinstall, dan beri peringatan bila versinya beda.
    // Catatan: instal via "Add .ZIP Library" TIDAK otomatis menginstall dependensi
    // (hanya Library Manager yang membaca `depends` di library.properties).
#ifndef FIREBASE_CLIENT_VERSION
    Serial.println("PERINGATAN IoTera: macro FIREBASE_CLIENT_VERSION tak ditemukan. Pastikan FirebaseClient terinstall (=1.1.8).");
#else
    {
        String fv = String(FIREBASE_CLIENT_VERSION);
        Serial.print("IoTera: FirebaseClient v");
        Serial.println(fv);
        if (fv != "1.1.8") {
            Serial.println("PERINGATAN IoTera: diuji dengan FirebaseClient =1.1.8. Versi lain belum diuji, stream dua-fase mungkin berperilaku beda.");
        }
    }
#endif

    // 1. Koneksi ke WiFi (NON-BLOCKING: hanya trigger, tidak while-timeout)
    WiFi.mode(WIFI_STA); // Set ESP agar hanya menjadi Station (Client), mematikan Access Point
    WiFi.setAutoReconnect(true);
    WiFi.disconnect();
    WiFi.begin(_ssid.c_str(), _password.c_str());
    _lastWifiAttempt = millis();
    Serial.println("Menghubungkan ke Wi-Fi (non-blocking, proses lain tetap jalan)...");

    // Konfigurasi koneksi SSL/TLS yang Insecure
    ssl_client.setInsecure();
    stream_ssl_client.setInsecure();
    poll_ssl_client.setInsecure();
#if defined(ESP8266)
    ssl_client.setBufferSizes(4096, 1024);
    stream_ssl_client.setBufferSizes(4096, 1024);
    poll_ssl_client.setBufferSizes(4096, 1024);
#endif

    // 2. Inisialisasi Firebase App
    initializeApp(aClient, app, getAuth(user_auth));
    app.getApp<RealtimeDatabase>(Database);
    Database.url("https://iotera-94b07-default-rtdb.asia-southeast1.firebasedatabase.app/");
}

void IoTeraDevice::loop() {
    app.loop();
    Database.loop();

    // WiFi belum nyambung (SSID salah / password salah / router mati):
    // jangan block, beri kesempatan proses user lain, retry tiap 5 detik.
    if (WiFi.status() != WL_CONNECTED) {
        if (millis() - _lastWifiAttempt >= 5000) {
            _lastWifiAttempt = millis();
            Serial.print("WiFi belum terhubung (status=");
            Serial.print(WiFi.status());
            Serial.println("). Mencoba lagi, proses lain tetap jalan...");
            WiFi.disconnect();
            WiFi.begin(_ssid.c_str(), _password.c_str());
        }
        // Stream harus didaftarkan ulang setelah WiFi pulih.
        // stopAsync(uid): cara RESMI menghentikan task stream di queue library
        // (membebaskan slot + menutup koneksinya dengan tertib).
        if (_streamStarted) {
            _wifiDropCount++;
            _pendingDiagReport = true;
        }
        _streamStarted = false;
        _streamStopPending = false; // mulai bersih saat WiFi pulih (fase stop diulang)
        streamClient.stopAsync("iotera_stream");
        return;
    }

    if (!app.ready()) return;

    // Heartbeat adaptif tiap 30 detik saat idle (koneksi TLS persisten, beban MCU praktis nol)
    if (millis() - _lastHeartbeat > 30000 || _lastHeartbeat == 0) {
        _sendHeartbeat();
    }

    // Laporkan error stream ke Firebase (path di bawah) agar bisa dipantau jarak jauh.
    // Pengiriman via aClient (sama seperti heartbeat), BUKAN di dalam callback,
    // agar tidak re-entrancy dengan Database.loop() yang sedang memproses stream.
    _reportPendingStreamError();
    // Diagnostik berkala: menjawab "MENGAPA mati setelah 24 jam", bukan sekadar error terakhir.
    _reportDiagnostics(false);
    // Polling perintah berkala (cara yang sama seperti heartbeat/diag):
    // jaring pengaman saat stream mati diam-diam. Interval 15 detik.
    _requestPoll();

    if (!_streamStarted) {
        // === RESUBSCRIBE DUA FASE (fix "stream tak bisa dibuat ulang") ===
        // FirebaseClient v1.1.8: stopAsync(uid) bersifat async — task lama
        // masih di queue saat get(uid) baru langsung diantrekan, sehingga
        // task BARU ikut tercancel dan stream tak pernah dapat dump/sync.
        // Fase 1: stop saja. Fase 2 (>=1.5 dtk kemudian): get baru.
        // Polling (pollClient, sse=false) tidak kena karena client & UID beda.
        if (_streamStopPending) {
            if (millis() - _streamStopMillis < 1500UL) {
                return; // beri waktu task lama benar-benar keluar dari queue
            }
            // Darurat: gagal beruntun -> socket TLS lama kemungkinan busuk
            // (half-open tanpa FIN). Tutup paksa agar handshake baru fresh.
            // Aman di sini karena queue stream sudah dikosongkan via stopAsync.
            if (_consecNoSync >= 3) {
                Serial.println("Stream gagal beruntun, hard-reset socket TLS...");
                stream_ssl_client.stop();
            }
            // Watchdog terakhir: heap/BearSSL fragmentation setelah puluhan jam
            // kadang hanya pulih via reboot. ~10x gagal ~= 10-15 menit.
            if (_consecNoSync >= 10) {
                Serial.println("Stream gagal 10x beruntun, restart MCU...");
                delay(200);
                ESP.restart();
                return;
            }
            _lastSubscribeAttempt = millis();
            _subscribeCount++;

            String streamPath = "/configurations/" + _deviceKey + "/states";

            // Pada FirebaseClient versi 1.1.x, callback dan parameter sse (true) dimasukkan langsung ke dalam get().
            // UID "iotera_stream" agar task bisa dihentikan spesifik via stopAsync(uid).
            Database.get(streamClient, streamPath.c_str(), AsyncResultCallback(IoTeraDevice::streamCallback), true, "iotera_stream");

            Serial.print("Siap menerima perintah dari Aplikasi IoTera... (heap=");
            Serial.print(ESP.getFreeHeap());
            Serial.print(", subs#");
            Serial.print(_subscribeCount);
            Serial.println(")");
            _streamStarted = true;
            _streamError = false;
            _streamStopPending = false;
            // PENTING: jangan set _lastStreamEvent = millis() di sini.
            // Nilai itu HANYA boleh diisi saat sync/dump atau perintah benar-benar
            // diterima (bukti downlink hidup). Kalau diisi optimistis di sini,
            // subscribe yang gagal diam-diam (tanpa dump, tanpa error — kasus
            // umum "mati setelah 24 jam" karena NAT/router menutup koneksi idle
            // atau task queue penuh) akan dianggap sehat sampai 6 jam.
            // Verifikasi 60 detik di bawah mengandalkan _lastStreamEvent yang jujur.
            _pendingDiagReport = true;
            return;
        }
        // Backoff: jangan spam request subscribe tiap iterasi loop.
        // Tanpa ini, retry agresif bisa kena throttle Firebase / kehabisan socket.
        bool resub = (_lastSubscribeAttempt != 0);
        if (resub && millis() - _lastSubscribeAttempt < 15000UL) {
            return;
        }
        if (!resub) {
            // Boot pertama: queue masih kosong, langsung subscribe tanpa stop.
            _lastSubscribeAttempt = millis();
            _subscribeCount++;

            String streamPath = "/configurations/" + _deviceKey + "/states";
            Database.get(streamClient, streamPath.c_str(), AsyncResultCallback(IoTeraDevice::streamCallback), true, "iotera_stream");

            Serial.print("Siap menerima perintah dari Aplikasi IoTera... (heap=");
            Serial.print(ESP.getFreeHeap());
            Serial.print(", subs#");
            Serial.print(_subscribeCount);
            Serial.println(")");
            _streamStarted = true;
            _streamError = false;
            _pendingDiagReport = true;
            return;
        }
        // Resubscribe: FASE 1 — stop saja, get-nya di iterasi berikutnya.
        // Hitung kegagalan beruntun: resub sebelumnya tak pernah dapat sync.
        if (_lastStreamEvent < _lastSubscribeAttempt) {
            if (_consecNoSync < 255) _consecNoSync++;
        } else {
            _consecNoSync = 0;
        }
        _ignoreNextCancel = true;
        streamClient.stopAsync("iotera_stream");
        _streamStopPending = true;
        _streamStopMillis = millis();
        _pendingDiagReport = true;
        return;
    } else {
        // Flag gema-cancel kedaluwarsa 30 dtk setelah subscribe: cancel yang
        // datang belakangan adalah error asli (mis. koneksi putus), bukan ulah kita.
        if (_ignoreNextCancel && millis() - _lastSubscribeAttempt >= 30000UL) {
            _ignoreNextCancel = false;
        }
        // Recovery: error ASLI langsung subscribe ulang; verifikasi subscribe
        // (tak ada sync/dump dalam 60 dtk berarti stream baru gagal terbentuk,
        // mis. request baru ikut tercancel) juga subscribe ulang; refresh paksa
        // tiap 1 jam agar koneksi idle yang dibunuh NAT/router secara diam-diam
        // (tanpa callback error — penyebab utama "mati setelah 24 jam padahal
        // heartbeat jalan") tidak dibiarkan menggantung sampai 6 jam.
        // Bukti lapangan (46 jam uptime, 0 error auth/network) menunjukkan stream
        // selamat dari refresh token per jam dengan sendirinya.
        // Catatan: heartbeat (uplink via aClient) TIDAK membuktikan stream hidup.
        unsigned long nowMs = millis();
        bool noSyncAfterResub = (_lastStreamEvent < _lastSubscribeAttempt
            && nowMs - _lastSubscribeAttempt > 60000UL);
        bool idleTooLong = (nowMs - _lastStreamEvent > 3600000UL);
        // Saat boot/first-subscribe _lastStreamEvent masih 0 -> jangan langsung
        // dianggap idleTooLong; tunggu verifikasi 60 detik di atas.
        if (_lastStreamEvent == 0) idleTooLong = noSyncAfterResub;
        if (_streamError || noSyncAfterResub || idleTooLong) {
            Serial.print("Stream terputus/timeout, subscribe ulang... (errCount=");
            Serial.print(_streamErrorCount);
            Serial.print(", heap=");
            Serial.print(ESP.getFreeHeap());
            Serial.print(", noSync=");
            Serial.print(noSyncAfterResub ? "1" : "0");
            Serial.print(", idle=");
            Serial.print(idleTooLong ? "1" : "0");
            Serial.println(")");
            _streamStarted = false;
            _streamError = false;
            _pendingDiagReport = true;
        }
    }
}

void IoTeraDevice::streamCallback(AsyncResult &aResult) {
    // Deteksi jika terjadi error atau terputus pada Stream
    if (aResult.isError()) {
        String emsg = aResult.error().message();
        String lower = emsg;
        lower.toLowerCase();
        // "operation was cancelled" dalam 30 dtk setelah stop()+subscribe ulang
        // adalah gema dari aksi kita sendiri (task lama yang dibunuh tertib),
        // bukan gangguan jaringan — abaikan agar tidak memicu resubscribe
        // beruntun + counter palsu. Di luar jendela itu, cancel = error asli.
        if (lower.indexOf("cancel") != -1 && _ignoreNextCancel
            && millis() - _lastSubscribeAttempt < 30000UL) {
            _ignoreNextCancel = false;
            _cancelIgnoredCount++;
            _pendingDiagReport = true;
            Serial.println("ℹ️ Stream cancel akibat subscribe ulang sendiri, diabaikan.");
            return;
        }
        Serial.println("⚠️ Stream Error/Disconnected: " + emsg);
        _streamError = true;
        if (_streamErrorCount < 255) _streamErrorCount++;
        // Hanya catat di sini; pengiriman ke Firebase dilakukan di loop()
        // (konteks instance, via aClient) lewat _reportPendingStreamError().
        _lastStreamErrorMsg = aResult.error().message();
        if (_lastStreamErrorMsg.length() > 120) {
            _lastStreamErrorMsg = _lastStreamErrorMsg.substring(0, 120);
        }
        _pendingErrorReport = true;
        return;
    }
    
    // Event info dari Firebase Client dikomentari karena isEvent() tidak didukung di versi ini
    // if (aResult.isEvent()) {
    //     Serial.println("ℹ️ Stream Event: " + aResult.appEvent().message());
    // }

    if (aResult.available()) {
        RealtimeDatabaseResult &RTDB = aResult.to<RealtimeDatabaseResult>();
        if (RTDB.isStream()) {
            if (_cmdCallback != nullptr) {
                String topic = RTDB.dataPath();
                if (topic.startsWith("/")) topic = topic.substring(1);
                
                // Otomatis hapus awalan "pin_" agar user bisa langsung mencocokkan nama asli (DX Improvement)
                if (topic.startsWith("pin_")) {
                    topic = topic.substring(4);
                }

                // Event dump awal "/" (snapshot penuh). DULU dibuang diam-diam —
                // itu yang membuat perintah HP yang masuk saat jeda resubscribe
                // hilang selamanya (divergen permanen). Sekarang diteruskan sebagai
                // topik "_sync" agar sketch bisa mengejar state terbaru, plus di-log
                // sebagai bukti stream baru benar-benar hidup.
                if (topic.length() == 0) {
                    _lastStreamEvent = millis(); // dump awal = bukti stream hidup
                    _lastSyncMillis = millis();
                    if (_syncCount < 65535) _syncCount++;
                    _ignoreNextCancel = false;
                    _consecNoSync = 0; // resub dua-fase berhasil, reset hitungan gagal
                    String full = RTDB.to<String>();
                    Serial.print("Stream sync/dump diterima (len=");
                    Serial.print(full.length());
                    Serial.print(", sync#");
                    Serial.print(_syncCount);
                    Serial.println(")");
                    _pendingDiagReport = true;
                    if (_cmdCallback != nullptr && full.length() < 2048) {
                        _cmdCallback("_sync", full);
                    }
                    return;
                }

                String payload = RTDB.to<String>();
                payload.trim();
                // Firebase menyimpan string dengan tanda kutip JSON ("0"),
                // buang agar perbandingan payload == "0"/"1" di sketch andal.
                if (payload.length() >= 2 && payload.startsWith("\"") && payload.endsWith("\"")) {
                    payload = payload.substring(1, payload.length() - 1);
                }
                _lastStreamEvent = millis();
                _lastCmdMillis = millis();
                _lastCmdTopic = topic;
                _lastStreamCmdTopic = topic;
                _lastStreamCmdValue = payload;
                _lastStreamCmdMillis = millis();
                if (_cmdCount < 65535) _cmdCount++;
                if (_syncCount < 65535 && _syncCount == 0) { /* sync pernah 0 tapi cmd masuk: tetap valid */ }
                _ignoreNextCancel = false; // stream baru terbukti hidup, flag gema kedaluwarsa
                _consecNoSync = 0; // downlink terbukti hidup
                _pendingDiagReport = true;
                _cmdCallback(topic, payload);
            }
        }
    }
}

void IoTeraDevice::_requestPoll() {
    // Cara yang sama seperti heartbeat/diag: kerja berkala non-blocking.
    if (WiFi.status() != WL_CONNECTED) return;
    if (!app.ready()) return;
    unsigned long nowMs = millis();
    // Proteksi macet: one-shot GET normal kembali < 30 detik. Kalau lebih,
    // anggap task hilang (mis. WiFi drop di tengah jalan) dan boleh coba lagi.
    if (_pollInFlight && nowMs - _lastPollAttempt > 30000UL) _pollInFlight = false;
    if (_pollInFlight) return;
    if (_lastPollAttempt != 0 && nowMs - _lastPollAttempt < 15000UL) return;
    _lastPollAttempt = nowMs;
    _pollInFlight = true;
    if (_pollCount < 65535) _pollCount++;

    String pollPath = "/configurations/" + _deviceKey + "/states";
    // sse=false -> one-shot GET berkala (bukan stream persisten).
    // UID beda dari stream agar stopAsync("iotera_stream") tidak membunuhnya.
    Database.get(pollClient, pollPath.c_str(), AsyncResultCallback(IoTeraDevice::pollCallback), false, "iotera_poll");
}

String IoTeraDevice::_jsonDataToString(FirebaseJsonData &d) {
    if (d.type == "string") return d.stringValue;
    else if (d.type == "int") return String(d.intValue);
    else if (d.type == "float") return String(d.floatValue);
    else if (d.type == "double") return String(d.doubleValue);
    else if (d.type == "boolean") return d.boolValue ? "true" : "false";
    else if (d.type == "object" || d.type == "array") return d.stringValue;
    else if (d.type == "null") return "null";
    return "";
}

String IoTeraDevice::_stripPinPrefix(const String &t) {
    if (t.startsWith("pin_")) return t.substring(4);
    return t;
}

// Ambil key top-level dari JSON object flat {"k1":v1,"k2":v2}.
// Mengembalikan jumlah key (max maxKeys). Cukup untuk node states yang flat.
int IoTeraDevice::_extractTopKeys(const String &json, String *keys, int maxKeys) {
    int n = 0;
    int depth = 0;
    bool inStr = false;
    bool esc = false;
    String cur = "";
    bool capture = false;
    for (unsigned int i = 0; i < json.length(); i++) {
        char c = json.charAt(i);
        if (inStr) {
            if (esc) { esc = false; if (capture) cur += c; }
            else if (c == '\\') { esc = true; if (capture) cur += c; }
            else if (c == '"') {
                inStr = false;
                if (capture && depth == 1) {
                    // Lihat ke depan: lewati spasi, harus ':' agar sah sebagai key.
                    unsigned int j = i + 1;
                    while (j < json.length() && (json.charAt(j) == ' ' || json.charAt(j) == '\t' || json.charAt(j) == '\n' || json.charAt(j) == '\r')) j++;
                    if (j < json.length() && json.charAt(j) == ':') {
                        if (n < maxKeys) keys[n++] = cur;
                        else return n;
                    }
                    capture = false;
                    cur = "";
                } else { capture = false; cur = ""; }
            } else { if (capture) cur += c; }
        } else {
            if (c == '"') {
                // Hanya kandidat key saat depth==1 (langsung di bawah root object).
                if (depth == 1) { inStr = true; capture = true; cur = ""; }
                else { inStr = true; capture = false; cur = ""; }
            } else if (c == '{') { depth++; }
            else if (c == '}') { if (depth > 0) depth--; }
        }
    }
    return n;
}

void IoTeraDevice::pollCallback(AsyncResult &aResult) {
    if (aResult.isError()) {
        _pollInFlight = false;
        String emsg = aResult.error().message();
        // Cancel akibat WiFi drop/resub stream bukan masalah poll: catat ringkas saja.
        _lastPollErrorMsg = emsg;
        if (_lastPollErrorMsg.length() > 120) _lastPollErrorMsg = _lastPollErrorMsg.substring(0, 120);
        _pendingDiagReport = true;
        return;
    }
    if (!aResult.available()) {
        _pollInFlight = false;
        return;
    }
    RealtimeDatabaseResult &RTDB = aResult.to<RealtimeDatabaseResult>();
    if (RTDB.isStream()) {
        // Seharusnya tak terjadi untuk sse=false; abaikan agar tak ganda dengan streamCallback.
        _pollInFlight = false;
        return;
    }
    String full = RTDB.to<String>();
    full.trim();
    _pollInFlight = false;
    if (full.length() == 0 || full == "null") {
        if (_lastPollJson.length() > 0) { _lastPollJson = ""; _pendingDiagReport = true; }
        return;
    }
    if (full.length() > 8192) {
        // Proteksi heap ESP8266/ESP32: snapshot terlalu besar, tunda sampai mengecil.
        _lastPollErrorMsg = "poll snapshot too large";
        _pendingDiagReport = true;
        return;
    }
    if (_lastPollJson.length() == 0) {
        // Poll pertama: jadikan baseline tanpa dispatch (hindari ledakan perintah saat boot).
        _lastPollJson = full;
        _pendingDiagReport = true;
        return;
    }
    if (full == _lastPollJson) return; // tidak ada perubahan

    // Diff: hanya key yang berubah yang di-dispatch, via cara berkala yang sama.
    // Sekaligus jadi penjamin stream: kalau poll yang menemukan perubahan,
    // berarti stream miss -> paksa subscribe ulang.
    const int MAXK = 30;
    String keys[MAXK];
    int nk = _extractTopKeys(full, keys, MAXK);
    FirebaseJson jsNew, jsOld;
    jsNew.setJsonData(full);
    jsOld.setJsonData(_lastPollJson);
    bool changed = false;
    bool streamMiss = false;
    for (int i = 0; i < nk; i++) {
        FirebaseJsonData dNew, dOld;
        bool hasNew = jsNew.get(dNew, keys[i]);
        if (!hasNew) continue;
        String vNew = _jsonDataToString(dNew);
        String vOld = "";
        bool hasOld = jsOld.get(dOld, keys[i]);
        if (hasOld) vOld = _jsonDataToString(dOld);
        else vOld = "<none>";
        if (vNew != vOld) {
            String topic = _stripPinPrefix(keys[i]);
            // Dedup: stream baru saja antar topik+nilai sama (<30 detik) -> sudah via stream, skip.
            bool dupStream = (topic == _lastStreamCmdTopic && vNew == _lastStreamCmdValue
                && millis() - _lastStreamCmdMillis < 30000UL);
            if (dupStream) continue;
            if (_cmdCallback != nullptr) {
                _cmdCallback(topic, vNew);
                changed = true;
                if (_cmdCount < 65535) _cmdCount++;
                if (_pollCmdCount < 65535) _pollCmdCount++;
                _lastCmdMillis = millis();
                _lastCmdTopic = topic + " (poll)";
                // Stream seharusnya dapat duluan (real-time). Kalau poll yang dapat
                // padahal stream ngaku sehat tapi idle lama -> stream miss.
                if (_streamStarted && !_streamError && millis() - _lastStreamEvent > 30000UL) {
                    streamMiss = true;
                }
            }
        }
    }
    // Key baru di atas MAXK tetap terdeteksi sebagai berubah (fallback bulk _poll).
    if (!changed && _cmdCallback != nullptr && full.length() < 2048) {
        // Hanya fallback bulk jika benar-benar beda dan bukan gema stream _sync.
        // Cek cepat: kalau baru ada event stream <30 detik, kemungkinan gema -> skip.
        if (millis() - _lastStreamEvent > 30000UL || _lastStreamEvent == 0) {
            _cmdCallback("_poll", full);
            if (_pollCmdCount < 65535) _pollCmdCount++;
            changed = true;
            if (_streamStarted && !_streamError) streamMiss = true;
        }
    }
    if (streamMiss) {
        if (_streamMissCount < 65535) _streamMissCount++;
        Serial.println("⚠️ Poll menemukan perintah yang dilewatkan stream -> subscribe ulang stream.");
        _streamStarted = false; // picu resubscribe di loop() berikutnya
        _streamError = false;
    }
    _lastPollJson = full;
    _pendingDiagReport = true;
}

void IoTeraDevice::sendSensorData(String topic, String value) {
    if (!app.ready()) {
        Serial.println("Gagal mengirim: Firebase belum siap (Menunggu Autentikasi / Internet).");
        return;
    }

    // Ganti garis miring (/) dengan underscore (_) sesuai dengan logic di Flutter app
    String safeTopic = topic;
    safeTopic.replace("/", "_");

    // Perbarui state di RTDB, maka HP akan seketika langsung merespon
    String path = "/configurations/" + _deviceKey + "/states/" + safeTopic;
    
    Serial.print("Mengirim data [");
    Serial.print(path);
    Serial.print("] -> ");
    Serial.println(value);

    Database.set<String>(aClient, path, value);

    // Piggyback: ikut segarkan heartbeat saat kirim data (max 1x per 10 detik),
    // sehingga alat yang aktif praktis nol tulis tambahan.
    if (millis() - _lastHeartbeat > 10000) {
        _sendHeartbeat();
    }
}

void IoTeraDevice::sendPinState(String pin, String value) {
    // Topik untuk pin secara konsisten menggunakan prefix "pin_" 
    // agar sesuai dengan yang diharapkan oleh aplikasi mobile.
    sendSensorData("pin_" + pin, value);
}

void IoTeraDevice::_sendHeartbeat() {
    _lastHeartbeat = millis();
    String hbPath = "/device_status/" + _deviceKey + "/heartbeat";
    Database.set<String>(aClient, hbPath, String(_lastHeartbeat));
}

void IoTeraDevice::_reportPendingStreamError() {
    if (!_pendingErrorReport) return;
    // Throttle: gabungkan error yang membanjir, max 1 laporan per 15 detik.
    if (millis() - _lastErrorReport < 15000UL && _lastErrorReport != 0) return;
    if (!app.ready()) return; // tetap pending, coba lagi di loop() berikutnya

    _lastErrorReport = millis();
    _pendingErrorReport = false;

    // Format ringkas: e<jumlah>|h<heap>|t<millis>|<pesan>
    String val = "e" + String(_streamErrorCount)
        + "|h" + String(ESP.getFreeHeap())
        + "|t" + String(millis())
        + "|" + _lastStreamErrorMsg;
    String errPath = "/device_status/" + _deviceKey + "/stream_error";
    Serial.print("Melaporkan stream error ke Firebase [");
    Serial.print(errPath);
    Serial.print("] -> ");
    Serial.println(val);
    Database.set<String>(aClient, errPath, val);
}

void IoTeraDevice::_reportDiagnostics(bool force) {
    unsigned long nowMs = millis();
    // Berkala 60 detik, atau segera jika ada kejadian penting (throttle 15 detik).
    bool periodic = (nowMs - _lastDiagReport > 60000UL || _lastDiagReport == 0);
    bool eventDriven = _pendingDiagReport && (nowMs - _lastDiagReport > 15000UL || _lastDiagReport == 0);
    if (!force && !periodic && !eventDriven) return;
    if (!app.ready()) return; // coba lagi di loop() berikutnya
    if (WiFi.status() != WL_CONNECTED) return;

    _lastDiagReport = nowMs;
    _pendingDiagReport = false;

    bool streamAlive = _streamStarted && !_streamError && _lastStreamEvent != 0;
    unsigned long eventAge = (_lastStreamEvent == 0) ? nowMs : (nowMs - _lastStreamEvent);
    unsigned long syncAge = (_lastSyncMillis == 0) ? nowMs : (nowMs - _lastSyncMillis);
    unsigned long cmdAge = (_lastCmdMillis == 0) ? nowMs : (nowMs - _lastCmdMillis);
    unsigned long uptime = nowMs - _bootMillis;
    int rssi = WiFi.RSSI();
    int heap = ESP.getFreeHeap();
    int q = -1; // taskCount() tidak ada di semua versi FirebaseClient, pakai -1 (tak dipakai untuk keputusan)

    // Format ringkas satu string agar hemat tulis + mudah dibaca di console/RTDB:
    // up=uptime_ms|heap=..|rssi=..|subs=..|sync=..|cmd=..|err=..|ign=..|wifidrop=..|alive=0/1|evAge=..|syncAge=..|cmdAge=..|q=..|auth=0/1|lastCmd=topik
    // + poll=..|pollcmd=..|pollErr=..|ns=consecNoSync|stp=stopPending (cara berkala yang sama seperti heartbeat/diag)
    String v = "up" + String(uptime)
        + "|heap" + String(heap)
        + "|rssi" + String(rssi)
        + "|subs" + String(_subscribeCount)
        + "|sync" + String(_syncCount)
        + "|cmd" + String(_cmdCount)
        + "|err" + String(_streamErrorCount)
        + "|ign" + String(_cancelIgnoredCount)
        + "|wifidrop" + String(_wifiDropCount)
        + "|alive" + String(streamAlive ? 1 : 0)
        + "|evAge" + String(eventAge)
        + "|syncAge" + String(syncAge)
        + "|cmdAge" + String(cmdAge)
        + "|q" + String(q)
        + "|auth" + String(app.ready() ? 1 : 0)
        + "|poll" + String(_pollCount)
        + "|pollcmd" + String(_pollCmdCount)
        + "|miss" + String(_streamMissCount)
        + "|ns" + String(_consecNoSync)
        + "|stp" + String(_streamStopPending ? 1 : 0)
        + "|lastCmd" + _lastCmdTopic
        + "|lastErr" + _lastStreamErrorMsg
        + "|pollErr" + _lastPollErrorMsg;
    if (v.length() > 600) v = v.substring(0, 600);
    String diagPath = "/device_status/" + _deviceKey + "/diag";
    Database.set<String>(aClient, diagPath, v);
}

void IoTeraDevice::setCommandCallback(CommandCallback callback) {
    _cmdCallback = callback;
}

bool IoTeraDevice::isConnected() {
    return WiFi.status() == WL_CONNECTED;
}

bool IoTeraDevice::waitForConnect(unsigned long timeoutMs) {
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
        delay(100);
        yield();
    }
    return WiFi.status() == WL_CONNECTED;
}

String IoTeraDevice::parseJson(String jsonString, String path) {
    FirebaseJson json;
    FirebaseJsonData jsonData;
    json.setJsonData(jsonString);
    
    if (json.get(jsonData, path)) {
        if (jsonData.type == "string") return jsonData.stringValue;
        else if (jsonData.type == "int") return String(jsonData.intValue);
        else if (jsonData.type == "float") return String(jsonData.floatValue);
        else if (jsonData.type == "double") return String(jsonData.doubleValue);
        else if (jsonData.type == "boolean") return jsonData.boolValue ? "true" : "false";
        else if (jsonData.type == "object" || jsonData.type == "array") return jsonData.stringValue; 
        else if (jsonData.type == "null") return "null";
    }
    return ""; // Kembalikan string kosong jika path tidak ditemukan
}
