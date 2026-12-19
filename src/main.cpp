#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_https_server.h>
#include <cstring>

#include "secrets.h"

#define PULSE_PIN_1         3
#define PULSE_PIN_2         2
#define WIFI1_LED_PIN       0
#define WIFI2_LED_PIN       1
#define PULSE_DURATION_MS   100
#define MDNS_NAME           "esp32-garage"
#define MAX_CLIENT_TOKENS   5
#define PAIRING_WINDOW_MS   (10UL * 60UL * 1000UL)
#define TLS_CERT_PATH       "/tls-cert.pem"
#define TLS_KEY_PATH        "/tls-key.pem"

static httpd_handle_t secureServer = nullptr;
static uint8_t* tlsCertData = nullptr;
static size_t tlsCertLen = 0;
static uint8_t* tlsKeyData = nullptr;
static size_t tlsKeyLen = 0;

static uint32_t authFailCount = 0;
static uint32_t authFailWindowStart = 0;

static char pairingCode[7] = "";
static uint32_t pairingUntilMs = 0;

static bool rateLimitOk() {
  uint32_t now = millis();
  if (now - authFailWindowStart > 60000) {
    authFailWindowStart = now;
    authFailCount = 0;
  }
  return authFailCount < 20;
}

static void authFailed() {
  authFailCount++;
}

static bool tokenEqualsStr(const char* expected, const String& provided) {
  size_t elen = strlen(expected);
  if (provided.length() != elen) {
    return false;
  }
  uint8_t diff = 0;
  for (size_t i = 0; i < elen; i++) {
    diff |= static_cast<uint8_t>(provided.charAt(i)) ^ static_cast<uint8_t>(expected[i]);
  }
  return diff == 0;
}

static bool isBootstrapToken(const String& tok) {
  return tokenEqualsStr(GARAGE_TOKEN, tok);
}

static bool isStoredClientToken(const String& tok) {
  Preferences prefs;
  if (!prefs.begin("garage", true)) {
    return false;
  }
  int count = prefs.getInt("tkCnt", 0);
  for (int i = 0; i < count && i < MAX_CLIENT_TOKENS; i++) {
    String key = "tk" + String(i);
    if (prefs.getString(key.c_str(), "") == tok) {
      prefs.end();
      return true;
    }
  }
  prefs.end();
  return false;
}

static String requestToken(httpd_req_t* req) {
  size_t len = httpd_req_get_hdr_value_len(req, "X-Garage-Token");
  if (len == 0) {
    return String();
  }
  char* value = static_cast<char*>(malloc(len + 1));
  if (!value) {
    return String();
  }
  if (httpd_req_get_hdr_value_str(req, "X-Garage-Token", value, len + 1) != ESP_OK) {
    free(value);
    return String();
  }
  value[len] = '\0';
  String token(value);
  free(value);
  return token;
}

static bool isAuthorized(httpd_req_t* req) {
  if (!rateLimitOk()) {
    return false;
  }
  String tok = requestToken(req);
  if (tok.length() > 0 && (isBootstrapToken(tok) || isStoredClientToken(tok))) {
    return true;
  }
  authFailed();
  return false;
}

static bool isBootstrapAuthorized(httpd_req_t* req) {
  if (!rateLimitOk()) {
    return false;
  }
  String tok = requestToken(req);
  if (tok.length() > 0 && isBootstrapToken(tok)) {
    return true;
  }
  authFailed();
  return false;
}

static void readBody(httpd_req_t* req, String& out) {
  out = "";
  size_t len = req->content_len;
  if (len == 0) {
    return;
  }
  if (len > 256) {
    len = 256;
  }
  uint8_t buf[257];
  int read = httpd_req_recv(req, reinterpret_cast<char*>(buf), len);
  if (read < 0) {
    return;
  }
  buf[read] = 0;
  out = String(reinterpret_cast<char*>(buf));
  out.trim();
}

static void sendJson(httpd_req_t* req, uint16_t code, const char* body) {
  httpd_resp_set_status(req, code == 200 ? "200 OK" :
                                    code == 401 ? "401 Unauthorized" :
                                    code == 403 ? "403 Forbidden" :
                                    code == 404 ? "404 Not Found" :
                                    code == 429 ? "429 Too Many Requests" :
                                    code == 507 ? "507 Insufficient Storage" :
                                    "400 Bad Request");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static void beginPairingWindow() {
  snprintf(pairingCode, sizeof(pairingCode), "%06lu", random(0, 1000000UL));
  pairingUntilMs = millis() + PAIRING_WINDOW_MS;
  Serial.println();
  Serial.println("=== Nieuwe telefoon koppelen ===");
  Serial.printf("Koppelcode (10 min): %s\n", pairingCode);
  Serial.println("Voer deze code in op de webpagina onder «Koppelen».");
  Serial.println("================================");
}

static bool pairingCodeOk(const String& code) {
  if (pairingUntilMs == 0 || millis() > pairingUntilMs) {
    return false;
  }
  return code == pairingCode;
}

static bool storeClientToken(const char* tokenHex) {
  Preferences prefs;
  if (!prefs.begin("garage", false)) {
    return false;
  }
  int count = prefs.getInt("tkCnt", 0);
  for (int i = 0; i < count; i++) {
    String key = "tk" + String(i);
    if (prefs.getString(key.c_str(), "") == tokenHex) {
      prefs.end();
      return true;
    }
  }
  if (count >= MAX_CLIENT_TOKENS) {
    prefs.end();
    return false;
  }
  String key = "tk" + String(count);
  prefs.putString(key.c_str(), tokenHex);
  prefs.putInt("tkCnt", count + 1);
  prefs.end();
  return true;
}

static int clearAllClientTokens() {
  Preferences prefs;
  if (!prefs.begin("garage", false)) {
    return -1;
  }

  int count = prefs.getInt("tkCnt", 0);
  if (count < 0) {
    count = 0;
  }
  if (count > MAX_CLIENT_TOKENS) {
    count = MAX_CLIENT_TOKENS;
  }

  for (int i = 0; i < MAX_CLIENT_TOKENS; i++) {
    String key = "tk" + String(i);
    prefs.remove(key.c_str());
  }
  prefs.putInt("tkCnt", 0);
  prefs.end();
  return count;
}

static void generateClientToken(char* out, size_t outSize) {
  static const char* hex = "0123456789abcdef";
  size_t n = (outSize > 1) ? outSize - 1 : 0;
  for (size_t i = 0; i < n; i++) {
    out[i] = hex[esp_random() % 16];
  }
  out[n] = '\0';
}

static bool loadTlsMaterial() {
  File certFile = LittleFS.open(TLS_CERT_PATH, "r");
  File keyFile = LittleFS.open(TLS_KEY_PATH, "r");
  if (!certFile || !keyFile) {
    if (certFile) certFile.close();
    if (keyFile) keyFile.close();
    Serial.println("TLS-certificaat ontbreekt: voer uploadfs uit.");
    return false;
  }

  tlsCertLen = certFile.size() + 1;
  tlsKeyLen = keyFile.size() + 1;
  tlsCertData = static_cast<uint8_t*>(malloc(tlsCertLen));
  tlsKeyData = static_cast<uint8_t*>(malloc(tlsKeyLen));
  if (!tlsCertData || !tlsKeyData) {
    free(tlsCertData);
    free(tlsKeyData);
    tlsCertData = nullptr;
    tlsKeyData = nullptr;
    certFile.close();
    keyFile.close();
    return false;
  }

  certFile.read(tlsCertData, tlsCertLen - 1);
  keyFile.read(tlsKeyData, tlsKeyLen - 1);
  tlsCertData[tlsCertLen - 1] = '\0';
  tlsKeyData[tlsKeyLen - 1] = '\0';
  size_t certRead = certFile.position();
  size_t keyRead = keyFile.position();
  certFile.close();
  keyFile.close();
  if (certRead != tlsCertLen - 1 || keyRead != tlsKeyLen - 1) {
    Serial.printf("TLS-lezen mislukt: cert %u/%u, sleutel %u/%u\n",
                  static_cast<unsigned>(certRead),
                  static_cast<unsigned>(tlsCertLen - 1),
                  static_cast<unsigned>(keyRead),
                  static_cast<unsigned>(tlsKeyLen - 1));
    free(tlsCertData);
    free(tlsKeyData);
    tlsCertData = nullptr;
    tlsKeyData = nullptr;
    tlsCertLen = 0;
    tlsKeyLen = 0;
    return false;
  }
  const char* certBegin = strstr(reinterpret_cast<const char*>(tlsCertData),
                                 "-----BEGIN CERTIFICATE-----");
  const char* certEnd = strstr(reinterpret_cast<const char*>(tlsCertData),
                               "-----END CERTIFICATE-----");
  const char* keyBegin = strstr(reinterpret_cast<const char*>(tlsKeyData),
                                "-----BEGIN ");
  if (!certBegin || !certEnd || !keyBegin) {
    Serial.printf("Ongeldig TLS-PEM: cert %u bytes, sleutel %u bytes\n",
                  static_cast<unsigned>(tlsCertLen - 1),
                  static_cast<unsigned>(tlsKeyLen - 1));
    free(tlsCertData);
    free(tlsKeyData);
    tlsCertData = nullptr;
    tlsKeyData = nullptr;
    tlsCertLen = 0;
    tlsKeyLen = 0;
    return false;
  }
  Serial.printf("TLS-certificaat geladen: cert %u bytes, sleutel %u bytes\n",
                static_cast<unsigned>(tlsCertLen - 1),
                static_cast<unsigned>(tlsKeyLen - 1));
  return true;
}

static esp_err_t serveUi(httpd_req_t* req) {
  (void)req;
  File f = LittleFS.open("/index.html", "r");
  if (!f) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "index.html ontbreekt - voer uploadfs uit");
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  uint8_t buf[512];
  while (f.available()) {
    size_t n = f.read(buf, sizeof(buf));
    if (n > 0) {
      if (httpd_resp_send_chunk(req, reinterpret_cast<char*>(buf), n) != ESP_OK) {
        f.close();
        return ESP_FAIL;
      }
    }
  }
  f.close();
  httpd_resp_send_chunk(req, nullptr, 0);
  return ESP_OK;
}

static esp_err_t handleStatus(httpd_req_t* req) {
  if (!isAuthorized(req)) {
    sendJson(req, 401, "{\"error\":\"unauthorized\"}");
    return ESP_OK;
  }
  String tok = requestToken(req);
  const char* role = isBootstrapToken(tok) ? "admin" : "client";
  bool pairingActive = pairingUntilMs != 0 && millis() < pairingUntilMs;
  char body[128];
  snprintf(body, sizeof(body),
           "{\"ok\":true,\"pairing\":%s,\"role\":\"%s\"}",
           pairingActive ? "true" : "false",
           role);
  sendJson(req, 200, body);
  return ESP_OK;
}

static void generatePulse(uint8_t pin) {
  Serial.printf("Relaispuls start: GPIO %u, duur %u ms\n",
                pin, PULSE_DURATION_MS);
  digitalWrite(pin, HIGH);
  delay(PULSE_DURATION_MS);
  digitalWrite(pin, LOW);
  Serial.printf("Relaispuls klaar: GPIO %u laag\n", pin);
}

static esp_err_t handleCmd(httpd_req_t* req) {
  if (!isAuthorized(req)) {
    Serial.println("Relaiscommando geweigerd: geen geldige gekoppelde sleutel.");
    sendJson(req, 401, "{\"error\":\"unauthorized\"}");
    return ESP_OK;
  }
  String body;
  readBody(req, body);
  if (body == "POORT1") {
    generatePulse(PULSE_PIN_1);
    sendJson(req, 200, "{\"ok\":true,\"cmd\":\"POORT1\",\"pulse_ms\":100}");
    return ESP_OK;
  }
  if (body == "POORT2") {
    generatePulse(PULSE_PIN_2);
    sendJson(req, 200, "{\"ok\":true,\"cmd\":\"POORT2\",\"pulse_ms\":100}");
    return ESP_OK;
  }
  sendJson(req, 400, "{\"error\":\"bad_cmd\"}");
  return ESP_OK;
}

static esp_err_t handlePair(httpd_req_t* req) {
  if (!rateLimitOk()) {
    sendJson(req, 429, "{\"error\":\"rate_limited\"}");
    return ESP_OK;
  }
  String body;
  readBody(req, body);
  if (!pairingCodeOk(body)) {
    authFailed();
    sendJson(req, 403, "{\"error\":\"invalid_code\"}");
    return ESP_OK;
  }
  char token[33];
  generateClientToken(token, sizeof(token));
  if (!storeClientToken(token)) {
    sendJson(req, 507, "{\"error\":\"token_slots_full\"}");
    return ESP_OK;
  }
  pairingUntilMs = 0;
  pairingCode[0] = '\0';
  Serial.println("Telefoon gekoppeld — nieuwe API-sleutel uitgegeven.");

  char out[96];
  snprintf(out, sizeof(out), "{\"ok\":true,\"token\":\"%s\"}", token);
  sendJson(req, 200, out);
  return ESP_OK;
}

static esp_err_t handlePairingMeta(httpd_req_t* req) {
  (void)req;
  bool active = pairingUntilMs != 0 && millis() < pairingUntilMs;
  sendJson(req, 200, active ? "{\"active\":true}" : "{\"active\":false}");
  return ESP_OK;
}

static esp_err_t handlePairingStart(httpd_req_t* req) {
  if (!isBootstrapAuthorized(req)) {
    Serial.println("Koppelcode geweigerd: geen geldige beheerderssleutel.");
    sendJson(req, 403, "{\"error\":\"admin_required\"}");
    return ESP_OK;
  }
  beginPairingWindow();
  uint32_t expiresSec = PAIRING_WINDOW_MS / 1000;
  char out[96];
  snprintf(out, sizeof(out),
           "{\"ok\":true,\"code\":\"%s\",\"expires_in\":%lu}",
           pairingCode,
           static_cast<unsigned long>(expiresSec));
  sendJson(req, 200, out);
  return ESP_OK;
}

static esp_err_t handleDevicesReset(httpd_req_t* req) {
  if (!isBootstrapAuthorized(req)) {
    Serial.println("Alle apparaten wissen geweigerd: geen geldige beheerderssleutel.");
    sendJson(req, 403, "{\"error\":\"admin_required\"}");
    return ESP_OK;
  }

  int removed = clearAllClientTokens();
  if (removed < 0) {
    Serial.println("Alle apparaten wissen mislukt: NVS kon niet worden geopend.");
    sendJson(req, 500, "{\"error\":\"storage_error\"}");
    return ESP_OK;
  }

  Serial.printf("Alle gekoppelde apparaten gewist: %d client-sleutels verwijderd.\n", removed);
  char out[64];
  snprintf(out, sizeof(out), "{\"ok\":true,\"removed\":%d}", removed);
  sendJson(req, 200, out);
  return ESP_OK;
}

static esp_err_t handleLocalDataTrace(httpd_req_t* req) {
  if (!isAuthorized(req)) {
    sendJson(req, 401, "{\"error\":\"unauthorized\"}");
    return ESP_OK;
  }

  String tok = requestToken(req);
  const char* role = isBootstrapToken(tok) ? "beheerder" : "gekoppeld apparaat";
  Serial.printf("Lokale gegevens gewist op telefoon (%s).\n", role);
  sendJson(req, 200, "{\"ok\":true}");
  return ESP_OK;
}

static bool startWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(MDNS_NAME);

  struct WifiProfile {
    const char* ssid;
    const char* password;
    const char* ip;
    const char* gateway;
    const char* subnet;
    const char* dns;
  };

  const WifiProfile profiles[] = {
    {WIFI_SSID, WIFI_PASS, WIFI1_IP, WIFI1_GATEWAY, WIFI1_SUBNET, WIFI1_DNS},
    {WIFI_SSID_2, WIFI_PASS_2, WIFI2_IP, WIFI2_GATEWAY, WIFI2_SUBNET, WIFI2_DNS},
  };

  for (uint8_t profileIndex = 0;
       profileIndex < sizeof(profiles) / sizeof(profiles[0]);
       profileIndex++) {
    const WifiProfile& profile = profiles[profileIndex];
    uint8_t ledPin = profileIndex == 0 ? WIFI1_LED_PIN : WIFI2_LED_PIN;
    IPAddress ip;
    IPAddress gateway;
    IPAddress subnet;
    IPAddress dns;
    ip.fromString(profile.ip);
    gateway.fromString(profile.gateway);
    subnet.fromString(profile.subnet);
    dns.fromString(profile.dns);

    WiFi.disconnect();
    WiFi.config(ip, gateway, subnet, dns);
    WiFi.begin(profile.ssid, profile.password);
    Serial.printf("WiFi verbinden met %s", profile.ssid);

    for (uint8_t i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
      digitalWrite(ledPin, (i & 1) ? LOW : HIGH);
      delay(250);
      Serial.print(".");
      digitalWrite(ledPin, (i & 1) ? HIGH : LOW);
      delay(250);
    }
    digitalWrite(ledPin, LOW);
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("Verbonden met %s\n", profile.ssid);
      digitalWrite(WIFI1_LED_PIN, LOW);
      digitalWrite(WIFI2_LED_PIN, LOW);
      digitalWrite(ledPin, HIGH);
      break;
    }

    Serial.printf("Verbinding mislukt: %s\n", profile.ssid);
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Geen WiFi-netwerk beschikbaar.");
    digitalWrite(WIFI1_LED_PIN, LOW);
    digitalWrite(WIFI2_LED_PIN, LOW);
    Serial.println("Herstart ESP32 na mislukte WiFi-verbinding.");
    delay(1000);
    ESP.restart();
    return false;
  }

  Serial.print("IP: ");
  Serial.println(WiFi.localIP());
  if (MDNS.begin(MDNS_NAME)) {
    Serial.printf("mDNS: https://%s.local/\n", MDNS_NAME);
  }
  return true;
}

static void registerRoutes() {
  httpd_uri_t routes[] = {
    {"/", HTTP_GET, &serveUi, nullptr},
    {"/index.html", HTTP_GET, &serveUi, nullptr},
    {"/admin", HTTP_GET, &serveUi, nullptr},
    {"/admin/", HTTP_GET, &serveUi, nullptr},
    {"/api/status", HTTP_GET, &handleStatus, nullptr},
    {"/api/cmd", HTTP_POST, &handleCmd, nullptr},
    {"/api/pair", HTTP_POST, &handlePair, nullptr},
    {"/api/pairing", HTTP_GET, &handlePairingMeta, nullptr},
    {"/api/pairing/start", HTTP_POST, &handlePairingStart, nullptr},
    {"/api/devices/reset", HTTP_POST, &handleDevicesReset, nullptr},
    {"/api/local-data/reset", HTTP_POST, &handleLocalDataTrace, nullptr},
  };
  for (const httpd_uri_t& route : routes) {
    httpd_register_uri_handler(secureServer, &route);
  }
}

void setup() {
  Serial.begin(115200);
  uint32_t usbWaitStart = millis();
  while (!Serial && millis() - usbWaitStart < 3000) {
    delay(10);
  }
  Serial.println("USB-CDC monitor gestart");
  pinMode(WIFI1_LED_PIN, OUTPUT);
  pinMode(WIFI2_LED_PIN, OUTPUT);
  digitalWrite(WIFI1_LED_PIN, LOW);
  digitalWrite(WIFI2_LED_PIN, LOW);
  pinMode(PULSE_PIN_1, OUTPUT);
  pinMode(PULSE_PIN_2, OUTPUT);
  digitalWrite(PULSE_PIN_1, LOW);
  digitalWrite(PULSE_PIN_2, LOW);
  randomSeed(esp_random());

  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount mislukt");
  }

  startWiFi();

  size_t littleFsTotal = LittleFS.totalBytes();
  size_t littleFsUsed = LittleFS.usedBytes();
  size_t littleFsFree = littleFsTotal > littleFsUsed
                        ? littleFsTotal - littleFsUsed
                        : 0;
  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t minFreeHeap = ESP.getMinFreeHeap();
  uint32_t maxAllocHeap = ESP.getMaxAllocHeap();
  uint32_t sketchSize = ESP.getSketchSize();
  uint32_t freeSketchSpace = ESP.getFreeSketchSpace();
  uint32_t flashSize = ESP.getFlashChipSize();

  Serial.println("=== Geheugenstatus na WiFi ===");
  Serial.printf("Heap: %lu KiB vrij, %lu KiB minimum, %lu KiB grootste allocatie\n",
                static_cast<unsigned long>(freeHeap / 1024),
                static_cast<unsigned long>(minFreeHeap / 1024),
                static_cast<unsigned long>(maxAllocHeap / 1024));
  Serial.printf("Firmware: %lu KiB, OTA-app-vrije ruimte: %lu KiB\n",
                static_cast<unsigned long>(sketchSize / 1024),
                static_cast<unsigned long>(freeSketchSpace / 1024));
  Serial.printf("Flashchip: %lu KiB, LittleFS: %u KiB vrij van %u KiB (%u KiB gebruikt)\n",
                static_cast<unsigned long>(flashSize / 1024),
                static_cast<unsigned>(littleFsFree / 1024),
                static_cast<unsigned>(littleFsTotal / 1024),
                static_cast<unsigned>(littleFsUsed / 1024));
  Serial.println("===============================");

  if (!loadTlsMaterial()) {
    Serial.println("Stop: geen TLS-certificaat in LittleFS.");
    while (true) {
      delay(1000);
    }
  }

  httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
  config.httpd.max_open_sockets = 8;
  config.httpd.max_uri_handlers = 16;
  config.httpd.backlog_conn = 8;
  config.httpd.lru_purge_enable = true;
  config.httpd.recv_wait_timeout = 10;
  config.httpd.send_wait_timeout = 10;
  config.tls_handshake_timeout_ms = 5000;
  config.servercert = tlsCertData;
  config.servercert_len = tlsCertLen;
  config.prvtkey_pem = tlsKeyData;
  config.prvtkey_len = tlsKeyLen;

  esp_err_t rc = httpd_ssl_start(&secureServer, &config);
  if (rc != ESP_OK) {
    Serial.printf("HTTPS-server start mislukt: 0x%X\n", rc);
    return;
  }
  registerRoutes();
  if (secureServer == nullptr) {
    Serial.println("HTTPS-server start mislukt (weinig geheugen?)");
    while (true) {
      delay(1000);
    }
  }

  Serial.println("HTTPS actief op poort 443 — accepteer het zelf-ondertekende certificaat in de browser.");
  Serial.println("Nieuwe telefoon: inloggen als beheerder → «Koppelcode genereren» op de webpagina.");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    startWiFi();
  }
  delay(10);
}