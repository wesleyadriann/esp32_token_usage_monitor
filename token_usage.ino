// AI Usage Monitor - ChatGPT OAuth experimental
// ESP32-C3 Super Mini, SSD1306 128x32. ChatGPT OAuth/usage endpoints are
// undocumented and are not an OpenAI-supported public API.
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <time.h>
#include <esp_system.h>
#include <esp_sntp.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <mbedtls/sha256.h>
#include <mbedtls/base64.h>
#include "secrets.h"
#include "root_ca.h"
#include "web_page.h"

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 32
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
WebServer server(80);
Preferences preferences;

// Client ID, redirect URI and extra parameters are copied from the cited
// Codex CLI integration. This does not imply OpenAI authorizes third-party reuse.
static const char *OAUTH_CLIENT_ID = "app_EMoamEEZ73f0CkXaXp7hrann";
static const char *OAUTH_REDIRECT = "http://localhost:1455/auth/callback";
static const char *OAUTH_AUTHORIZE = "https://auth.openai.com/oauth/authorize";
static const char *OAUTH_TOKEN = "https://auth.openai.com/oauth/token";
static const char *USAGE_URL = "https://chatgpt.com/backend-api/wham/usage";

String accessToken, refreshToken, accountId;
time_t tokenExpiresAt = 0;
time_t lastSuccessfulPollAt = 0;
String pendingVerifier, pendingState;
String lastConsumedCodeDigest;
bool authenticated = false;
String authStatus = "Desconectado";
String lastUsageStatus = "Ainda não consultado";
String lastUpdated;
String usageJson;
unsigned long lastOledUpdate = 0;
static const unsigned long WIFI_RETRY_INITIAL_MS = 5000;
static const unsigned long WIFI_RETRY_MAX_MS = 30000;
static const unsigned long WIFI_CONNECT_TIMEOUT_MS = 60000;
static const unsigned long USAGE_POLL_INTERVAL_DEFAULT_MS = 60000;
unsigned long USAGE_POLL_INTERVAL_MS = USAGE_POLL_INTERVAL_DEFAULT_MS;
unsigned long wifiRetryDelayMs = WIFI_RETRY_INITIAL_MS;
unsigned long lastWifiRetryMs = 0;
unsigned long lastUsagePollMs = 0;
unsigned long lastSuccessfulPollMs = 0;
unsigned long wifiAttemptStartedMs = 0;
unsigned long wifiPendingIpSinceMs = 0;
unsigned long ipBannerUntilMs = 0;
bool wasWifiConnected = false;
bool webServerBeginCalled = false;
bool timeServiceConfigured = false;
volatile bool ntpSyncOccurred = false;
bool wifiAttemptInProgress = false;
bool wifiPendingIpObserved = false;
bool wifiDhcpTimeoutReleased = false;
bool wifiLastRequestRejected = false;
bool usagePollInProgress = false;
String usagePollStatus = "Nunca consultado";
SemaphoreHandle_t usageFetchMutex = nullptr;
uint32_t wifiRetryCount = 0;
IPAddress lastDisplayedIp;
bool hasLastDisplayedIp = false;
static const uint8_t WIFI_EVENT_ASSOCIATED = 0x01;
volatile uint8_t wifiEventState = 0;

void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  (void)info;
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      wifiEventState = WIFI_EVENT_ASSOCIATED;
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      wifiEventState = WIFI_EVENT_ASSOCIATED;
      break;
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
      wifiEventState = WIFI_EVENT_ASSOCIATED;
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      {
        uint8_t reason = info.wifi_sta_disconnected.reason;
        Serial.printf("[%lu ms] WiFi desconectado: Reason %u - %s\n",
                      millis(), reason, WiFi.disconnectReasonName((wifi_err_reason_t)reason));
        wifiEventState = 0;
        break;
      }
    case ARDUINO_EVENT_WIFI_STA_STOP:
      wifiEventState = 0;
      break;
    default:
      break;
  }
}

const char *wifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS: return "aguardando IP";
    case WL_NO_SSID_AVAIL: return "sem SSID";
    case WL_SCAN_COMPLETED: return "scan concluido";
    case WL_CONNECTED: return "conectado";
    case WL_CONNECT_FAILED: return "falha conexao";
    case WL_CONNECTION_LOST: return "perda conexao";
    case WL_DISCONNECTED: return "desconectado";
    default: return "desconhecido";
  }
}

void logWifiStatus(const char *event) {
  wl_status_t status = WiFi.status();
  Serial.printf("[%lu ms] Wi-Fi: %s; status=%s (%d)\n", millis(), event, wifiStatusName(status), (int)status);
}

bool clockReady() {
  return ntpSyncOccurred && time(nullptr) >= 1700000000;
}

void onNtpTimeSync(struct timeval *tv) {
  (void)tv;
  ntpSyncOccurred = true;
}

void noteUsableIp(bool forceBanner = false) {
  const IPAddress ip = WiFi.localIP();
  if (ip == IPAddress(0, 0, 0, 0)) return;
  if (forceBanner || !hasLastDisplayedIp || ip != lastDisplayedIp) {
    lastDisplayedIp = ip;
    hasLastDisplayedIp = true;
    ipBannerUntilMs = millis() + 5000;
    Serial.printf("[%lu ms] IPv4 local atual: %s\n", millis(), ip.toString().c_str());
  }
}

void showOled(const char *line1, const char *line2 = "") {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 2);
  display.println(line1);
  display.println(line2);
  display.display();
}

void sendJson(int code, const String &body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json; charset=utf-8", body);
}
String serializeJsonDoc(JsonDocument &doc) {
  String body;
  serializeJson(doc, body);
  return body;
}
void sendJsonError(int code, const String &message) {
  JsonDocument doc;
  doc["error"] = message;
  sendJson(code, serializeJsonDoc(doc));
}
bool localClient() {
  IPAddress remote = server.client().remoteIP(), ip = WiFi.localIP(), mask = WiFi.subnetMask();
  uint32_t r = (uint32_t)remote, i = (uint32_t)ip, m = (uint32_t)mask;
  return WiFi.status() == WL_CONNECTED && (r & m) == (i & m);
}
bool postIsSameOrigin() {
  String expected = "http://" + WiFi.localIP().toString();
  return server.header("Origin") == expected && server.header("X-AI-Monitor") == "1";
}
bool guardApi(bool post = false) {
  if (!localClient()) {
    sendJsonError(403, "Acesso permitido somente na rede local");
    return false;
  }
  if (post && !postIsSameOrigin()) {
    sendJsonError(403, "Origem da requisicao recusada");
    return false;
  }
  return true;
}

String base64Url(const uint8_t *data, size_t len) {
  unsigned char out[160];
  size_t olen = 0;
  if (mbedtls_base64_encode(out, sizeof(out) - 1, &olen, data, len) != 0) return "";
  String s;
  s.reserve(olen);
  for (size_t i = 0; i < olen; i++) {
    char c = (char)out[i];
    if (c == '+') c = '-';
    else if (c == '/') c = '_';
    else if (c == '=') continue;
    s += c;
  }
  return s;
}
String randomUrlToken(size_t bytes) {
  uint8_t b[48];
  if (bytes > sizeof(b)) return "";
  esp_fill_random(b, bytes);
  return base64Url(b, bytes);
}
String urlEncode(const String &s) {
  const char *hex = "0123456789ABCDEF";
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}
String urlDecode(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    if (s[i] == '%' && i + 2 < s.length()) {
      char h[3] = { s[i + 1], s[i + 2], 0 };
      char *e = nullptr;
      long v = strtol(h, &e, 16);
      if (e && *e == 0) {
        out += (char)v;
        i += 2;
      } else out += s[i];
    } else if (s[i] == '+') out += ' ';
    else out += s[i];
  }
  return out;
}
String queryValue(const String &query, const String &name) {
  int p = 0;
  while (p < (int)query.length()) {
    int end = query.indexOf('&', p);
    if (end < 0) end = query.length();
    int eq = query.indexOf('=', p);
    if (eq >= 0 && eq < end && query.substring(p, eq) == name) return urlDecode(query.substring(eq + 1, end));
    p = end + 1;
  }
  return "";
}
bool jsonString(const String &json, const char *key, String &value) {
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return false;
  JsonVariantConst field = doc[key];
  if (!field.is<const char *>()) return false;
  value = field.as<const char *>();
  return true;
}
bool jsonNumber(const String &json, const char *key, double &value) {
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return false;
  JsonVariantConst field = doc[key];
  if (field.isNull() || !field.is<double>()) return false;
  value = field.as<double>();
  return true;
}
bool jsonObject(const String &json, const char *key, String &object) {
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return false;
  JsonVariantConst field = doc[key];
  if (!field.is<JsonObjectConst>()) return false;
  object = "";
  serializeJson(field, object);
  return object.length() > 0;
}
String jwtStringClaim(const String &jwt, const char *claim) {
  int a = jwt.indexOf('.'), b = jwt.indexOf('.', a + 1);
  if (a < 0 || b < 0) return "";
  String payload = jwt.substring(a + 1, b);
  payload.replace('-', '+');
  payload.replace('_', '/');
  while (payload.length() % 4) payload += '=';
  unsigned char decoded[3072];
  size_t olen = 0;
  if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &olen, (const unsigned char *)payload.c_str(), payload.length()) != 0) return "";
  decoded[olen] = 0;
  String claims = (char *)decoded, result;
  jsonString(claims, claim, result);
  return result;
}
String jwtPayload(const String &jwt) {
  int a = jwt.indexOf('.'), b = jwt.indexOf('.', a + 1);
  if (a < 0 || b < 0) return "";
  String payload = jwt.substring(a + 1, b);
  payload.replace('-', '+');
  payload.replace('_', '/');
  while (payload.length() % 4) payload += '=';
  unsigned char decoded[3072];
  size_t olen = 0;
  if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &olen, (const unsigned char *)payload.c_str(), payload.length()) != 0) return "";
  decoded[olen] = 0;
  return String((char *)decoded);
}
void deriveTokenClaims() {
  if (accessToken.length() > 0) {
    String claim = jwtStringClaim(accessToken, "chatgpt_account_id");
    if (claim.length()) accountId = claim;
    if (tokenExpiresAt == 0) {
      double exp = 0;
      if (jsonNumber(jwtPayload(accessToken), "exp", exp)) tokenExpiresAt = (time_t)exp;
    }
  }
}

void persistCredentials() {
  // NVS is not encrypted by default; enable ESP32 flash/NVS encryption for
  // protection at rest on a deployed device.
  preferences.begin("chatgpt", false);
  preferences.putString("access", accessToken);
  preferences.putString("refresh", refreshToken);
  preferences.putString("account", accountId);
  preferences.putULong64("expires", (uint64_t)tokenExpiresAt);
  preferences.end();
}
void clearCredentials() {
  accessToken = "";
  refreshToken = "";
  accountId = "";
  tokenExpiresAt = 0;
  authenticated = false;
  preferences.begin("chatgpt", false);
  preferences.clear();
  preferences.end();
  authStatus = "Desconectado";
  usageJson = "";
  lastUpdated = "";
  lastUsageStatus = "Ainda não consultado";
  usagePollStatus = "Nunca consultado";
  lastSuccessfulPollMs = 0;
  lastSuccessfulPollAt = 0;
  lastUsagePollMs = 0;
  // Não limpa o intervalo de polling (namespace separado)
}
void loadCredentials() {
  preferences.begin("chatgpt", true);
  accessToken = preferences.getString("access", "");
  refreshToken = preferences.getString("refresh", "");
  accountId = preferences.getString("account", "");
  tokenExpiresAt = (time_t)preferences.getULong64("expires", 0);
  preferences.end();
  preferences.begin("chatgpt_cfg", true);
  USAGE_POLL_INTERVAL_MS = preferences.getULong64("poll_interval", USAGE_POLL_INTERVAL_DEFAULT_MS);
  preferences.end();
  authenticated = accessToken.length() > 0;
  authStatus = authenticated ? "Autenticado" : "Desconectado";
  if (authenticated) deriveTokenClaims();
}

void savePollInterval(unsigned long intervalMs) {
  if (intervalMs < 10000) intervalMs = 10000;      // min 10s
  if (intervalMs > 3600000) intervalMs = 3600000;  // max 1h
  USAGE_POLL_INTERVAL_MS = intervalMs;
  preferences.begin("chatgpt_cfg", false);
  preferences.putULong64("poll_interval", intervalMs);
  preferences.end();
}

bool httpsRequest(const char *url, const String &method, const String &body, const String &bearer, String &response, int &status) {
  WiFiClientSecure client;
  client.setCACert(ROOT_CA_BUNDLE);
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, url)) return false;
  if (method == "POST") {
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    status = http.POST((uint8_t *)body.c_str(), body.length());
  } else {
    if (bearer.length()) http.addHeader("Authorization", String("Bearer ") + bearer);
    if (bearer.length() && String(url) == USAGE_URL && accountId.length()) http.addHeader("chatgpt-account-id", accountId);
    http.addHeader("Accept", "application/json");
    status = http.GET();
  }
  if (status > 0) response = http.getString();
  http.end();
  return status > 0;
}
bool exchangeCode(const String &code, const String &verifier, String &error) {
  String body = "grant_type=authorization_code&code=" + urlEncode(code) + "&redirect_uri=" + urlEncode(OAUTH_REDIRECT) + "&client_id=" + urlEncode(OAUTH_CLIENT_ID) + "&code_verifier=" + urlEncode(verifier);
  String response;
  int status = 0;
  if (!httpsRequest(OAUTH_TOKEN, "POST", body, "", response, status)) {
    error = "Falha TLS/rede ao trocar o código";
    return false;
  }
  String newAccess, newRefresh, idToken;
  if (status < 200 || status >= 300 || !jsonString(response, "access_token", newAccess) || newAccess.length() == 0) {
    error = "Provedor recusou a troca OAuth (HTTP " + String(status) + "). Confirme client ID/redirect; nenhum contorno foi tentado.";
    return false;
  }
  jsonString(response, "refresh_token", newRefresh);
  jsonString(response, "id_token", idToken);
  double expires = 0;
  if (jsonNumber(response, "expires_in", expires)) tokenExpiresAt = time(nullptr) + (time_t)expires;
  else tokenExpiresAt = 0;
  accessToken = newAccess;
  refreshToken = newRefresh;
  accountId = jwtStringClaim(idToken, "chatgpt_account_id");
  if (accountId.length() == 0) accountId = jwtStringClaim(accessToken, "chatgpt_account_id");
  authenticated = true;
  authStatus = "Autenticado";
  persistCredentials();
  return true;
}
bool refreshAccess(String &error) {
  if (refreshToken.length() == 0) {
    error = "Sessão expirada; conecte novamente";
    return false;
  }
  String body = "client_id=" + urlEncode(OAUTH_CLIENT_ID) + "&grant_type=refresh_token&refresh_token=" + urlEncode(refreshToken) + "&scope=" + urlEncode("openid profile email");
  String response;
  int status = 0;
  if (!httpsRequest(OAUTH_TOKEN, "POST", body, "", response, status)) {
    error = "Falha TLS/rede ao renovar sessão";
    return false;
  }
  String newAccess, newRefresh;
  if (status < 200 || status >= 300) {
    error = (status == 400 || status == 401 || status == 403) ? "Sessão expirada: renovação recusada (HTTP " + String(status) + ")" : "Falha temporária ao renovar sessão (HTTP " + String(status) + ")";
    return false;
  }
  if (!jsonString(response, "access_token", newAccess)) {
    error = "Resposta de renovação inválida";
    return false;
  }
  jsonString(response, "refresh_token", newRefresh);
  accessToken = newAccess;
  if (newRefresh.length()) refreshToken = newRefresh;
  double expires = 0;
  tokenExpiresAt = jsonNumber(response, "expires_in", expires) ? time(nullptr) + (time_t)expires : 0;
  deriveTokenClaims();
  persistCredentials();
  return true;
}
bool ensureFresh(String &error) {
  if (!authenticated || !accessToken.length()) {
    error = "Conta não autenticada";
    return false;
  }
  if (refreshToken.length() && tokenExpiresAt && time(nullptr) > tokenExpiresAt - 120) return refreshAccess(error);
  return true;
}
bool fetchUsage(String &error) {
  if (!clockReady()) {
    error = "Aguardando sincronização do relógio via NTP";
    lastUsageStatus = error;
    usagePollStatus = error;
    return false;
  }
  if (!ensureFresh(error)) {
    lastUsageStatus = error;
    usagePollStatus = error;
    return false;
  }
  String response;
  int status = 0;
  if (!httpsRequest(USAGE_URL, "GET", "", accessToken, response, status)) {
    error = "Falha TLS/rede na consulta";
    lastUsageStatus = error;
    usagePollStatus = error;
    return false;
  }
  if (status == 401 && refreshToken.length()) {
    if (!refreshAccess(error)) {
      lastUsageStatus = error;
      usagePollStatus = error;
      return false;
    }
    if (!httpsRequest(USAGE_URL, "GET", "", accessToken, response, status)) {
      error = "Falha TLS/rede após renovar";
      lastUsageStatus = error;
      usagePollStatus = error;
      return false;
    }
  }
  if (status < 200 || status >= 300) {
    error = status == 401 ? "Sessão expirada; reconecte a conta" : "Consulta recusada (HTTP " + String(status) + ")";
    lastUsageStatus = error;
    usagePollStatus = error;
    return false;
  }
  String rate;
  if (!jsonObject(response, "rate_limit", rate)) {
    error = "Resposta sem rate_limit reconhecível";
    lastUsageStatus = error;
    usagePollStatus = error;
    return false;
  }
  usageJson = rate;
  struct tm now;
  if (getLocalTime(&now, 10)) {
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S BRT", &now);
    lastUpdated = buf;
  } else lastUpdated = "Horário indisponível";
  lastUsageStatus = "Consulta OK";
  usagePollStatus = "Consulta OK";
  lastSuccessfulPollMs = millis();
  lastSuccessfulPollAt = time(nullptr);
  return true;
}

bool parseWindow(const String &json, const char *key, double &percent, long &resetIn, long &duration, bool &hasDuration, bool &found) {
  String obj;
  found = jsonObject(json, key, obj);
  if (!found) return false;
  double n = 0;
  if (!jsonNumber(obj, "used_percent", n)) return false;
  percent = n;
  double seconds = 0;
  hasDuration = jsonNumber(obj, "limit_window_seconds", seconds);
  duration = hasDuration ? (long)seconds : 0;
  double reset = 0;
  if (jsonNumber(obj, "reset_at", reset)) resetIn = (long)reset - (long)time(nullptr);
  else if (jsonNumber(obj, "reset_after_seconds", reset)) resetIn = (long)reset;
  else resetIn = -1;
  return true;
}
void addWindowJson(JsonObject root, const char *field, const char *sourceKey) {
  double percent = 0;
  long reset = -1, duration = 0;
  bool hasDuration = false, found = false;
  if (!parseWindow(usageJson, sourceKey, percent, reset, duration, hasDuration, found)) {
    root[field] = nullptr;
    return;
  }
  JsonObject window = root[field].to<JsonObject>();
  window["used_percent"] = percent;
  if (hasDuration) window["window_seconds"] = duration;
  if (reset >= -1) window["reset_in_seconds"] = reset;
}
void compactDuration(long seconds, char *out, size_t size) {
  if (seconds <= 0) {
    snprintf(out, size, "?");
    return;
  }
  if (seconds % 86400 == 0) snprintf(out, size, "%ldd", seconds / 86400);
  else if (seconds % 3600 == 0) snprintf(out, size, "%ldh", seconds / 3600);
  else if (seconds % 60 == 0) snprintf(out, size, "%ldm", seconds / 60);
  else snprintf(out, size, "%lds", seconds);
}
void compactRemaining(long seconds, char *out, size_t size) {
  if (seconds < 0) {
    snprintf(out, size, "?");
    return;
  }
  if (seconds == 0) {
    snprintf(out, size, "0m");
    return;
  }
  long days = seconds / 86400, hours = (seconds % 86400) / 3600, minutes = (seconds % 3600) / 60;
  if (days) snprintf(out, size, "%ldd%ldh", days, hours);
  else if (hours) snprintf(out, size, "%ldh%02ldm", hours, minutes);
  else snprintf(out, size, "%ldm", minutes);
}
void displayWindowLine(const char *key, const char *prefix, char *line, size_t size) {
  double percent = 0;
  long reset = -1, duration = 0;
  bool hasDuration = false, found = false;
  if (!parseWindow(usageJson, key, percent, reset, duration, hasDuration, found)) {
    snprintf(line, size, "%s indisponivel", prefix);
    return;
  }
  char d[8], r[10];
  compactDuration(hasDuration ? duration : 0, d, sizeof(d));
  compactRemaining(reset, r, sizeof(r));
  snprintf(line, size, "%s %.0f%% %s r%s", prefix, percent, d, r);
}
void displayUsageOled() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  if (!authenticated) display.println(authStatus.startsWith("Erro") ? "CHATGPT ERROR" : "CHATGPT AUTH");
  else if (lastUsageStatus != "Ainda não consultado" && lastUsageStatus != "Consulta OK") display.println("CHATGPT ERROR");
  else display.println("CHATGPT OK");
  char line[22];
  displayWindowLine("primary_window", "P", line, sizeof(line));
  display.println(line);
  displayWindowLine("secondary_window", "S", line, sizeof(line));
  display.println(line);
  // Linha 4: timestamp + polling status (combined to fit 32px)
  if (lastUpdated.length() >= 19) {
    display.print("Atual ");
    display.print(lastUpdated.substring(11, 19));
    display.print(" BRT ");
  } else {
    display.print("Aguardando consulta ");
  }
  if (usagePollInProgress) display.println("Poll...");
  else if (lastSuccessfulPollMs == 0) display.println("Poll: nunca");
  else if (millis() - lastSuccessfulPollMs > USAGE_POLL_INTERVAL_MS * 3) display.println("Poll: old");
  else display.println("Poll: ok");
  display.display();
}
void displayIpBannerOled() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("WI-FI CONECTADO");
  display.println("Endereco IP:");
  display.println(lastDisplayedIp.toString());
  display.println("IP para testar painel");
  display.display();
}
void displayWifiRetryOled() {
  const uint8_t eventState = wifiEventState;
  const bool ipPending = wifiPendingIpObserved && !wifiDhcpTimeoutReleased;
  const wl_status_t status = WiFi.status();
  const bool associated = (eventState & WIFI_EVENT_ASSOCIATED) || status == WL_IDLE_STATUS || status == WL_CONNECTED;
  unsigned long elapsed = ipPending ? millis() - wifiPendingIpSinceMs : (wifiAttemptInProgress ? millis() - wifiAttemptStartedMs : millis() - lastWifiRetryMs);
  unsigned long interval = ipPending ? WIFI_CONNECT_TIMEOUT_MS : (wifiAttemptInProgress ? WIFI_CONNECT_TIMEOUT_MS : wifiRetryDelayMs);
  unsigned long remainingMs = elapsed >= interval ? 0 : interval - elapsed;
  unsigned long remainingSeconds = (remainingMs + 999) / 1000;
  char line[22];
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println(associated ? "WI-FI SEM IP" : "WI-FI DESCONECTADO");
  uint32_t shownAttempt = wifiRetryCount + (wifiAttemptInProgress || wifiLastRequestRejected ? 0 : 1);
  const char *attemptLabel = wifiAttemptInProgress ? "Pedido #%lu ativo" : (wifiLastRequestRejected ? "Pedido #%lu recusado" : "Proximo pedido #%lu");
  snprintf(line, sizeof(line), attemptLabel, (unsigned long)shownAttempt);
  display.println(line);
  if (ipPending) snprintf(line, sizeof(line), "Assoc.; DHCP pendente");
  else snprintf(line, sizeof(line), "Status: %s", wifiStatusName(status));
  display.println(line);
  const char *timerLabel = ipPending ? "IP em: %lus" : (wifiAttemptInProgress ? "Timeout em: %lus" : "Backoff: %lus");
  snprintf(line, sizeof(line), timerLabel, remainingSeconds);
  display.println(line);
  display.display();
}
String statusJson() {
  IPAddress ip = WiFi.localIP();
  bool ready = WiFi.status() == WL_CONNECTED && ip != IPAddress(0, 0, 0, 0);
  JsonDocument doc;
  doc["wifi"] = ready;
  doc["ip"] = ready ? ip.toString() : String("");
  return serializeJsonDoc(doc);
}
String chatStatusJson() {
  JsonDocument doc;
  const time_t now = time(nullptr);
  const bool stale = lastSuccessfulPollMs != 0 && millis() - lastSuccessfulPollMs > USAGE_POLL_INTERVAL_MS * 3;
  doc["authenticated"] = authenticated;
  doc["status"] = authStatus;
  doc["last_usage"] = lastUsageStatus;
  doc["poll_status"] = usagePollInProgress ? "Consultando..." : (stale ? "Desatualizado" : usagePollStatus);
  doc["poll_stale"] = stale;
  doc["last_poll"] = lastSuccessfulPollAt ? (uint64_t)lastSuccessfulPollAt * 1000ULL : 0ULL;
  doc["last_poll_human"] = lastSuccessfulPollAt && now >= lastSuccessfulPollAt ? String((long)(now - lastSuccessfulPollAt)) + "s atras" : "nunca";
  doc["poll_interval_s"] = USAGE_POLL_INTERVAL_MS / 1000;
  return serializeJsonDoc(doc);
}
String makeAuthorizationUrl() {
  pendingVerifier = randomUrlToken(32);
  pendingState = randomUrlToken(32);
  if (!pendingVerifier.length() || !pendingState.length()) return "";
  uint8_t digest[32];
  if (mbedtls_sha256((const unsigned char *)pendingVerifier.c_str(), pendingVerifier.length(), digest, 0) != 0) return "";
  String challenge = base64Url(digest, sizeof(digest));
  String url = String(OAUTH_AUTHORIZE) + "?response_type=code&client_id=" + urlEncode(OAUTH_CLIENT_ID) + "&redirect_uri=" + urlEncode(OAUTH_REDIRECT) + "&scope=" + urlEncode("openid profile email offline_access") + "&code_challenge=" + urlEncode(challenge) + "&code_challenge_method=S256&state=" + urlEncode(pendingState) + "&id_token_add_organizations=true&codex_cli_simplified_flow=true";
  return url;
}
bool parseCallback(const String &url, String &code, String &state, String &error) {
  if (!url.startsWith("http://localhost:1455/auth/callback?")) {
    error = "Callback inválido: use a URL completa de localhost:1455/auth/callback";
    return false;
  }
  int q = url.indexOf('?');
  String query = url.substring(q + 1);
  int hash = query.indexOf('#');
  if (hash >= 0) query = query.substring(0, hash);
  if (queryValue(query, "error").length()) {
    error = "Autorização recusada pelo provedor";
    return false;
  }
  code = queryValue(query, "code");
  state = queryValue(query, "state");
  if (code.length() == 0 || state.length() == 0) {
    error = "Callback sem code ou state";
    return false;
  }
  if (state != pendingState) {
    error = "State não confere; callback recusado";
    return false;
  }
  return true;
}
String codeDigest(const String &code) {
  uint8_t digest[32];
  if (mbedtls_sha256((const unsigned char *)code.c_str(), code.length(), digest, 0) != 0) return "";
  return base64Url(digest, sizeof(digest));
}
void updateOled() {
  if (millis() - lastOledUpdate < 2000) return;
  lastOledUpdate = millis();
  const bool ipReady = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
  if (!ipReady) {
    displayWifiRetryOled();
    return;
  }
  if (hasLastDisplayedIp && (int32_t)(ipBannerUntilMs - millis()) > 0) {
    displayIpBannerOled();
    return;
  }
  displayUsageOled();
}

void handleRoot() {
  if (!localClient()) {
    server.send(403, "text/plain", "Local network only");
    return;
  }
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  server.send_P(200, "text/html; charset=utf-8", WEB_PAGE);
}
void handleStatus() {
  if (!guardApi()) return;
  sendJson(200, statusJson());
}
void handleChatStatus() {
  if (!guardApi()) return;
  sendJson(200, chatStatusJson());
}
void handleConnect() {
  if (!guardApi(true)) return;
  String url = makeAuthorizationUrl();
  if (!url.length()) {
    sendJsonError(500, "Falha ao gerar PKCE");
    return;
  }
  authStatus = "Aguardando autorização";
  JsonDocument doc;
  doc["authorization_url"] = url;
  sendJson(200, serializeJsonDoc(doc));
}
void handleCallback() {
  if (!guardApi(true)) return;
  if (!clockReady()) {
    sendJsonError(503, "Relógio aguardando sincronização NTP; aguarde e reenvie a mesma URL de callback. O fluxo OAuth não foi consumido.");
    return;
  }
  String callback = server.arg("callback"), code, state, error, verifier = pendingVerifier;
  if (!parseCallback(callback, code, state, error)) {
    sendJsonError(400, error);
    callback = "";
    return;
  }
  String digest = codeDigest(code);
  if (!digest.length() || digest == lastConsumedCodeDigest) {
    code = "";
    callback = "";
    sendJsonError(400, "Authorization code já utilizado ou inválido");
    return;
  }
  lastConsumedCodeDigest = digest;
  // Consumir state/verifier antes da troca garante uso único, inclusive em falha.
  pendingState = "";
  pendingVerifier = "";
  callback = "";
  authStatus = "Validando autenticação";
  if (!exchangeCode(code, verifier, error)) {
    code = "";
    verifier = "";
    authStatus = "Erro OAuth";
    sendJsonError(502, error);
    return;
  }
  code = "";
  verifier = "";
  JsonDocument doc;
  doc["ok"] = true;
  doc["message"] = "Autenticação concluída";
  sendJson(200, serializeJsonDoc(doc));
}
void handleDisconnect() {
  if (!guardApi(true)) return;
  pendingState = "";
  pendingVerifier = "";
  clearCredentials();
  authStatus = "Desconectado";
  showOled("CHATGPT AUTH", WiFi.localIP().toString().c_str());
  JsonDocument doc;
  doc["ok"] = true;
  sendJson(200, serializeJsonDoc(doc));
}
void handleUsage() {
  if (!guardApi()) return;
  if (!usageFetchMutex || xSemaphoreTake(usageFetchMutex, 0) != pdTRUE) {
    sendJsonError(409, "Consulta de utilização já em andamento");
    return;
  }
  usagePollInProgress = true;
  usagePollStatus = "Consultando...";
  String error;
  const bool ok = fetchUsage(error);
  usagePollInProgress = false;
  lastUsagePollMs = millis();
  if (!ok && (error.startsWith("Sessão expirada") || error.startsWith("Renovação recusada"))) {
    clearCredentials();
    authStatus = "Erro: sessão expirada";
  }
  xSemaphoreGive(usageFetchMutex);
  if (!ok) {
    int httpStatus = error.startsWith("Aguardando sincronizacao") ? 503 : 502;
    sendJsonError(httpStatus, error);
    return;
  }
  JsonDocument doc;
  doc["status"] = lastUsageStatus;
  doc["updated"] = lastUpdated;
  doc["poll_status"] = usagePollStatus;
  doc["poll_stale"] = false;
  doc["last_poll"] = lastSuccessfulPollAt ? (uint64_t)lastSuccessfulPollAt * 1000ULL : 0ULL;
  doc["last_poll_human"] = lastSuccessfulPollAt ? String((long)(time(nullptr) - lastSuccessfulPollAt)) + "s atras" : "nunca";
  doc["poll_interval_s"] = USAGE_POLL_INTERVAL_MS / 1000;
  JsonObject root = doc.as<JsonObject>();
  addWindowJson(root, "primary", "primary_window");
  addWindowJson(root, "secondary", "secondary_window");
  sendJson(200, serializeJsonDoc(doc));
}
void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

String pollIntervalJson() {
  static const unsigned long options[] = { 30000, 60000, 120000, 300000, 600000 };
  JsonDocument doc;
  doc["current"] = USAGE_POLL_INTERVAL_MS;
  doc["min"] = 10000;
  doc["max"] = 3600000;
  JsonArray values = doc["options"].to<JsonArray>();
  for (unsigned long option : options) values.add(option);
  return serializeJsonDoc(doc);
}

void handleGetPollInterval() {
  if (!guardApi()) return;
  sendJson(200, pollIntervalJson());
}

void handleSetPollInterval() {
  if (!guardApi(true)) return;
  String intervalStr = server.arg("interval");
  unsigned long interval = intervalStr.toInt();
  if (interval == 0) {
    sendJsonError(400, "intervalo inválido");
    return;
  }
  savePollInterval(interval);
  lastUsagePollMs = 0;
  sendJson(200, pollIntervalJson());
}

void configureWebRoutes() {
  const char *headers[] = { "Origin", "X-AI-Monitor" };
  server.collectHeaders(headers, 2);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/chatgpt/status", HTTP_GET, handleChatStatus);
  server.on("/api/chatgpt/connect", HTTP_POST, handleConnect);
  server.on("/api/chatgpt/callback", HTTP_POST, handleCallback);
  server.on("/api/chatgpt/disconnect", HTTP_POST, handleDisconnect);
  server.on("/api/chatgpt/usage", HTTP_GET, handleUsage);
  server.on("/api/chatgpt/poll-interval", HTTP_GET, handleGetPollInterval);
  server.on("/api/chatgpt/poll-interval", HTTP_POST, handleSetPollInterval);
  server.onNotFound(handleNotFound);
}

void serviceWiFiAndServer() {
  const wl_status_t status = WiFi.status();
  const IPAddress localIp = WiFi.localIP();
  const bool connected = status == WL_CONNECTED && localIp != IPAddress(0, 0, 0, 0);
  const uint8_t eventState = wifiEventState;
  const bool associated = (eventState & WIFI_EVENT_ASSOCIATED) || status == WL_IDLE_STATUS || status == WL_CONNECTED;
  const bool pendingIp = !connected && associated;

  if (connected) {
    wifiRetryDelayMs = WIFI_RETRY_INITIAL_MS;
    wifiRetryCount = 0;
    wifiAttemptInProgress = false;
    wifiLastRequestRejected = false;
    wifiPendingIpObserved = false;
    wifiDhcpTimeoutReleased = false;
    if (!timeServiceConfigured) {
      sntp_set_time_sync_notification_cb(onNtpTimeSync);
      configTime(-3 * 3600, 0, "pool.ntp.org", "time.nist.gov");
      timeServiceConfigured = true;
      Serial.printf("[%lu ms] Sincronizacao NTP iniciada (BRT UTC-3)\n", millis());
    }
    noteUsableIp(!wasWifiConnected);
    if (!webServerBeginCalled) {
      server.begin();
      webServerBeginCalled = true;
      Serial.printf("[%lu ms] server.begin() chamado; confirme acesso HTTP em /api/status\n", millis());
    }
    wasWifiConnected = true;
    return;
  }

  if (wasWifiConnected) {
    logWifiStatus("conexao perdida");
    if (webServerBeginCalled) {
      server.stop();
      webServerBeginCalled = false;
      Serial.printf("[%lu ms] HTTP server parado ate o Wi-Fi voltar\n", millis());
    }
    wasWifiConnected = false;
    lastWifiRetryMs = millis();
    wifiRetryDelayMs = WIFI_RETRY_INITIAL_MS;
    wifiRetryCount = 0;
    wifiAttemptInProgress = false;
    timeServiceConfigured = false;
  }

  // Keep DHCP/association pending independent from wifiAttemptInProgress:
  // WL_IDLE_STATUS also occurs after an associated station loses its IPv4.
  if (pendingIp) {
    if (!wifiPendingIpObserved) {
      wifiPendingIpObserved = true;
      wifiPendingIpSinceMs = millis();
      Serial.printf("[%lu ms] Associacao presente, aguardando IPv4; nao chamar reconnect durante ate %lu ms\n", millis(), WIFI_CONNECT_TIMEOUT_MS);
    }
  } else {
    wifiPendingIpObserved = false;
    wifiDhcpTimeoutReleased = false;
  }

  if (pendingIp && !wifiDhcpTimeoutReleased) {
    const unsigned long pendingAge = millis() - wifiPendingIpSinceMs;
    if (pendingAge < WIFI_CONNECT_TIMEOUT_MS) return;
    Serial.printf("[%lu ms] Prazo DHCP/IPv4 expirou apos %lu ms; liberando retry com backoff\n", millis(), pendingAge);
    wifiDhcpTimeoutReleased = true;
    wifiAttemptInProgress = false;
    lastWifiRetryMs = millis();
  }

  // Do not end an accepted reconnect from a possibly stale status value.
  // The core reports association and IP asynchronously through Wi-Fi events.
  if (wifiAttemptInProgress) {
    const unsigned long attemptAge = millis() - wifiAttemptStartedMs;
    if (attemptAge < WIFI_CONNECT_TIMEOUT_MS) return;
    Serial.printf("[%lu ms] Tentativa Wi-Fi #%lu falhou/expirou; status=%s (%d), duracao=%lu ms\n",
                  millis(), (unsigned long)wifiRetryCount, wifiStatusName(status), (int)status, attemptAge);
    wifiAttemptInProgress = false;
    lastWifiRetryMs = millis();
  }

  if (millis() - lastWifiRetryMs >= wifiRetryDelayMs) {
    const uint32_t nextAttempt = wifiRetryCount + 1;
    const unsigned long nextBackoff = min(wifiRetryDelayMs * 2, WIFI_RETRY_MAX_MS);
    Serial.printf("[%lu ms] Enviando pedido de reconexao #%lu; status=%s (%d); proximo backoff apos falha=%lu ms\n",
                  millis(), (unsigned long)nextAttempt, wifiStatusName(status), (int)status, nextBackoff);
    const bool requested = WiFi.reconnect();
    wifiRetryCount = nextAttempt;
    wifiAttemptStartedMs = millis();
    lastWifiRetryMs = wifiAttemptStartedMs;
    wifiRetryDelayMs = nextBackoff;
    wifiAttemptInProgress = requested;
    wifiLastRequestRejected = !requested;
    if (requested) {
      wifiPendingIpObserved = false;
      wifiDhcpTimeoutReleased = false;
      Serial.printf("[%lu ms] Pedido #%lu aceito pelo core; isso nao confirma associacao/IP; aguardando ate %lu ms\n",
                    millis(), (unsigned long)wifiRetryCount, WIFI_CONNECT_TIMEOUT_MS);
    } else {
      Serial.printf("[%lu ms] Pedido #%lu recusado; nenhuma tentativa ativa; proximo pedido em %lu ms\n",
                    millis(), (unsigned long)wifiRetryCount, wifiRetryDelayMs);
    }
  }
}


// FreeRTOS task for non-blocking usage polling
void pollUsageTask(void *parameter) {
  for (;;) {
    if (authenticated && !usagePollInProgress) {
      const bool wifiConnected = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
      if (wifiConnected && millis() - lastUsagePollMs >= USAGE_POLL_INTERVAL_MS) {
        if (usageFetchMutex && xSemaphoreTake(usageFetchMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          usagePollInProgress = true;
          usagePollStatus = "Consultando...";
          lastUsagePollMs = millis();
          // Atualiza OLED imediatamente para mostrar "carregando..."
          updateOled();
          String error;
          bool ok = fetchUsage(error);
          usagePollInProgress = false;
          if (!ok && (error.startsWith("Sessão expirada") || error.startsWith("Renovação recusada"))) {
            // Sessão expirada no polling automático - limpar credenciais
            clearCredentials();
            authStatus = "Erro: sessão expirada";
          }
          xSemaphoreGive(usageFetchMutex);
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5000));  // check every 5s
  }
}

// Keep a stub for compatibility (no-op, actual work in task)
void pollUsageIfNeeded() {
  // Polling now runs in FreeRTOS task
}

void setup() {
  Serial.begin(115200);
  unsigned long serialWaitStarted = millis();
  while (!Serial && millis() - serialWaitStarted < 2000) delay(10);
  delay(250);
  Wire.begin();
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    while (true) delay(1000);
  }
  Serial.println("AI Usage Monitor: inicializando Wi-Fi (credenciais omitidas)");
  showOled("Iniciando Wi-Fi...");
  loadCredentials();
  configureWebRoutes();
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(false);
  Serial.println("[Wi-Fi] Tentativa #1 via WiFi.begin; aguardando associacao sem bloquear setup");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  wifiRetryCount = 1;
  wifiAttemptStartedMs = millis();
  wifiAttemptInProgress = true;
  logWifiStatus("tentativa inicial iniciada");
  lastWifiRetryMs = millis();

  // Create polling task
  xTaskCreateUniversal(pollUsageTask, "pollUsage", 8192, NULL, 1, NULL, CONFIG_ARDUINO_RUNNING_CORE);
  Serial.println("[Sistema] Task de polling de uso iniciada");

  // Initialize mutex for usage fetch
  usageFetchMutex = xSemaphoreCreateMutex();
  if (!usageFetchMutex) {
    Serial.println("[ERRO] Falha ao criar mutex de uso");
  }
}
void loop() {
  serviceWiFiAndServer();
  if (webServerBeginCalled) server.handleClient();
  updateOled();
  delay(5);
}
