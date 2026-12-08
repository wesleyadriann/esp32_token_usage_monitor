// AI Usage Monitor - ChatGPT OAuth experimental
// ESP32-C3 Super Mini, SSD1306 128x32. ChatGPT OAuth/usage endpoints are
// undocumented and are not an OpenAI-supported public API.
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <time.h>
#include <esp_system.h>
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
unsigned long wifiRetryDelayMs = WIFI_RETRY_INITIAL_MS;
unsigned long lastWifiRetryMs = 0;
unsigned long wifiAttemptStartedMs = 0;
bool wasWifiConnected = false;
bool webServerRunning = false;
bool timeServiceConfigured = false;
bool wifiAttemptInProgress = false;
uint32_t wifiRetryCount = 0;

const char *wifiStatusName(wl_status_t status) {
  switch(status) {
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
  wl_status_t status=WiFi.status();
  Serial.printf("[%lu ms] Wi-Fi: %s; status=%s (%d)\n",millis(),event,wifiStatusName(status),(int)status);
}

void showOled(const char *line1, const char *line2 = "") {
  display.clearDisplay(); display.setTextSize(1); display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 2); display.println(line1); display.println(line2); display.display();
}

String jsonEscape(const String &s) {
  String out; out.reserve(s.length()+8);
  for (size_t i=0;i<s.length();i++) { char c=s[i]; if(c=='"'||c=='\\'){out+='\\';out+=c;} else if(c=='\n')out+="\\n"; else if(c=='\r')out+="\\r"; else if((uint8_t)c>=0x20)out+=c; }
  return out;
}
void sendJson(int code, const String &body) { server.sendHeader("Cache-Control","no-store"); server.send(code,"application/json; charset=utf-8",body); }
bool localClient() {
  IPAddress remote=server.client().remoteIP(), ip=WiFi.localIP(), mask=WiFi.subnetMask();
  uint32_t r=(uint32_t)remote, i=(uint32_t)ip, m=(uint32_t)mask;
  return WiFi.status()==WL_CONNECTED && (r&m)==(i&m);
}
bool postIsSameOrigin() {
  String expected="http://"+WiFi.localIP().toString();
  return server.header("Origin")==expected && server.header("X-AI-Monitor")=="1";
}
bool guardApi(bool post=false) {
  if(!localClient()){sendJson(403,"{\"error\":\"Acesso permitido somente na rede local\"}");return false;}
  if(post&&!postIsSameOrigin()){sendJson(403,"{\"error\":\"Origem da requisicao recusada\"}");return false;}
  return true;
}

String base64Url(const uint8_t *data,size_t len) {
  unsigned char out[160]; size_t olen=0;
  if(mbedtls_base64_encode(out,sizeof(out)-1,&olen,data,len)!=0)return "";
  String s; s.reserve(olen); for(size_t i=0;i<olen;i++){char c=(char)out[i];if(c=='+')c='-';else if(c=='/')c='_';else if(c=='=')continue;s+=c;} return s;
}
String randomUrlToken(size_t bytes) { uint8_t b[48]; if(bytes>sizeof(b))return ""; esp_fill_random(b,bytes); return base64Url(b,bytes); }
String urlEncode(const String &s) {
  const char *hex="0123456789ABCDEF"; String out;
  for(size_t i=0;i<s.length();i++){uint8_t c=s[i];if(isalnum(c)||c=='-'||c=='_'||c=='.'||c=='~')out+=(char)c;else{out+='%';out+=hex[c>>4];out+=hex[c&15];}} return out;
}
String urlDecode(const String &s) {
  String out; for(size_t i=0;i<s.length();i++){if(s[i]=='%'&&i+2<s.length()){char h[3]={s[i+1],s[i+2],0};char *e=nullptr;long v=strtol(h,&e,16);if(e&&*e==0){out+=(char)v;i+=2;}else out+=s[i];}else if(s[i]=='+')out+=' ';else out+=s[i];}return out;
}
String queryValue(const String &query,const String &name) {
  int p=0;while(p<(int)query.length()){int end=query.indexOf('&',p);if(end<0)end=query.length();int eq=query.indexOf('=',p);if(eq>=0&&eq<end&&query.substring(p,eq)==name)return urlDecode(query.substring(eq+1,end));p=end+1;}return "";
}
bool jsonString(const String &json,const char *key,String &value) {
  String needle=String("\"")+key+"\"";int p=json.indexOf(needle);if(p<0)return false;p=json.indexOf(':',p+needle.length());if(p<0)return false;p++;
  while(p<(int)json.length()&&isspace(json[p]))p++;if(p>=(int)json.length()||json[p]!='\"')return false;p++;
  value="";while(p<(int)json.length()){char c=json[p++];if(c=='\"')return true;if(c=='\\'&&p<(int)json.length()){char e=json[p++];if(e=='n')value+='\n';else if(e=='r')value+='\r';else if(e=='t')value+='\t';else value+=e;}else value+=c;}return false;
}
bool jsonNumber(const String &json,const char *key,double &value) {
  String needle=String("\"")+key+"\"";int p=json.indexOf(needle);if(p<0)return false;p=json.indexOf(':',p+needle.length());if(p<0)return false;p++;
  while(p<(int)json.length()&&isspace(json[p]))p++;int end=p;while(end<(int)json.length()&&(isDigit(json[end])||json[end]=='-'||json[end]=='+'||json[end]=='.'||json[end]=='e'||json[end]=='E'))end++;if(end==p)return false;value=json.substring(p,end).toDouble();return true;
}
bool jsonObject(const String &json,const char *key,String &object) {
  String needle=String("\"")+key+"\"";int p=json.indexOf(needle);if(p<0)return false;p=json.indexOf(':',p+needle.length());if(p<0)return false;p=json.indexOf('{',p);if(p<0)return false;
  int start=p,depth=0;bool quoted=false,escape=false;for(;p<(int)json.length();p++){char c=json[p];if(quoted){if(escape)escape=false;else if(c=='\\')escape=true;else if(c=='\"')quoted=false;continue;}if(c=='\"')quoted=true;else if(c=='{')depth++;else if(c=='}'&&--depth==0){object=json.substring(start,p+1);return true;}}return false;
}
String jwtStringClaim(const String &jwt,const char *claim) {
  int a=jwt.indexOf('.'),b=jwt.indexOf('.',a+1);if(a<0||b<0)return "";String payload=jwt.substring(a+1,b);payload.replace('-','+');payload.replace('_','/');while(payload.length()%4)payload+='=';
  unsigned char decoded[3072];size_t olen=0;if(mbedtls_base64_decode(decoded,sizeof(decoded)-1,&olen,(const unsigned char*)payload.c_str(),payload.length())!=0)return "";decoded[olen]=0;String claims=(char*)decoded,result;jsonString(claims,claim,result);return result;
}
String jwtPayload(const String &jwt) {
  int a=jwt.indexOf('.'),b=jwt.indexOf('.',a+1);if(a<0||b<0)return "";String payload=jwt.substring(a+1,b);payload.replace('-','+');payload.replace('_','/');while(payload.length()%4)payload+='=';
  unsigned char decoded[3072];size_t olen=0;if(mbedtls_base64_decode(decoded,sizeof(decoded)-1,&olen,(const unsigned char*)payload.c_str(),payload.length())!=0)return "";decoded[olen]=0;return String((char*)decoded);
}
void deriveTokenClaims() {
  if(accessToken.length()>0){String claim=jwtStringClaim(accessToken,"chatgpt_account_id");if(claim.length())accountId=claim;if(tokenExpiresAt==0){double exp=0;if(jsonNumber(jwtPayload(accessToken),"exp",exp))tokenExpiresAt=(time_t)exp;}}
}

void persistCredentials() {
  // NVS is not encrypted by default; enable ESP32 flash/NVS encryption for
  // protection at rest on a deployed device.
  preferences.begin("chatgpt",false);preferences.putString("access",accessToken);preferences.putString("refresh",refreshToken);preferences.putString("account",accountId);preferences.putULong64("expires",(uint64_t)tokenExpiresAt);preferences.end();
}
void clearCredentials() {
  accessToken="";refreshToken="";accountId="";tokenExpiresAt=0;authenticated=false;
  preferences.begin("chatgpt",false);preferences.clear();preferences.end();authStatus="Desconectado";usageJson="";lastUpdated="";lastUsageStatus="Ainda não consultado";
}
void loadCredentials() {
  preferences.begin("chatgpt",true);accessToken=preferences.getString("access","");refreshToken=preferences.getString("refresh","");accountId=preferences.getString("account","");tokenExpiresAt=(time_t)preferences.getULong64("expires",0);preferences.end();
  authenticated=accessToken.length()>0;authStatus=authenticated?"Autenticado":"Desconectado";if(authenticated)deriveTokenClaims();
}

bool httpsRequest(const char *url,const String &method,const String &body,const String &bearer,String &response,int &status) {
  WiFiClientSecure client;client.setCACert(ROOT_CA_BUNDLE);HTTPClient http;http.setTimeout(15000);
  if(!http.begin(client,url))return false;
  if(method=="POST"){http.addHeader("Content-Type","application/x-www-form-urlencoded");status=http.POST((uint8_t*)body.c_str(),body.length());}
  else {if(bearer.length())http.addHeader("Authorization",String("Bearer ")+bearer);if(bearer.length()&&String(url)==USAGE_URL&&accountId.length())http.addHeader("chatgpt-account-id",accountId);http.addHeader("Accept","application/json");status=http.GET();}
  if(status>0)response=http.getString();http.end();return status>0;
}
bool exchangeCode(const String &code,const String &verifier,String &error) {
  String body="grant_type=authorization_code&code="+urlEncode(code)+"&redirect_uri="+urlEncode(OAUTH_REDIRECT)+"&client_id="+urlEncode(OAUTH_CLIENT_ID)+"&code_verifier="+urlEncode(verifier);
  String response;int status=0;if(!httpsRequest(OAUTH_TOKEN,"POST",body,"",response,status)){error="Falha TLS/rede ao trocar o código";return false;}
  String newAccess,newRefresh,idToken;if(status<200||status>=300||!jsonString(response,"access_token",newAccess)||newAccess.length()==0){error="Provedor recusou a troca OAuth (HTTP "+String(status)+"). Confirme client ID/redirect; nenhum contorno foi tentado.";return false;}
  jsonString(response,"refresh_token",newRefresh);jsonString(response,"id_token",idToken);double expires=0;if(jsonNumber(response,"expires_in",expires))tokenExpiresAt=time(nullptr)+(time_t)expires;else tokenExpiresAt=0;
  accessToken=newAccess;refreshToken=newRefresh;accountId=jwtStringClaim(idToken,"chatgpt_account_id");if(accountId.length()==0)accountId=jwtStringClaim(accessToken,"chatgpt_account_id");authenticated=true;authStatus="Autenticado";persistCredentials();return true;
}
bool refreshAccess(String &error) {
  if(refreshToken.length()==0){error="Sessão expirada; conecte novamente";return false;}
  String body="client_id="+urlEncode(OAUTH_CLIENT_ID)+"&grant_type=refresh_token&refresh_token="+urlEncode(refreshToken)+"&scope="+urlEncode("openid profile email");
  String response;int status=0;if(!httpsRequest(OAUTH_TOKEN,"POST",body,"",response,status)){error="Falha TLS/rede ao renovar sessão";return false;}
  String newAccess,newRefresh;if(status<200||status>=300||!jsonString(response,"access_token",newAccess)){error="Renovação recusada (HTTP "+String(status)+"); reconecte a conta";return false;}
  jsonString(response,"refresh_token",newRefresh);accessToken=newAccess;if(newRefresh.length())refreshToken=newRefresh;double expires=0;tokenExpiresAt=jsonNumber(response,"expires_in",expires)?time(nullptr)+(time_t)expires:0;deriveTokenClaims();persistCredentials();return true;
}
bool ensureFresh(String &error) {if(!authenticated||!accessToken.length()){error="Conta não autenticada";return false;}if(refreshToken.length()&&tokenExpiresAt&&time(nullptr)>tokenExpiresAt-120)return refreshAccess(error);return true;}
bool fetchUsage(String &error) {
  if(time(nullptr)<1700000000){error="Aguardando sincronizacao do relogio via NTP";lastUsageStatus=error;return false;}
  if(!ensureFresh(error))return false;String response;int status=0;
  if(!httpsRequest(USAGE_URL,"GET","",accessToken,response,status)){error="Falha TLS/rede na consulta";lastUsageStatus=error;return false;}
  if(status==401&&refreshToken.length()){if(!refreshAccess(error))return false;if(!httpsRequest(USAGE_URL,"GET","",accessToken,response,status)){error="Falha TLS/rede após renovar";return false;}}
  if(status<200||status>=300){error=status==401?"Sessão expirada; reconecte a conta":"Consulta recusada (HTTP "+String(status)+")";lastUsageStatus=error;return false;}
  String rate;if(!jsonObject(response,"rate_limit",rate)){error="Resposta sem rate_limit reconhecível";lastUsageStatus=error;return false;}
  usageJson=rate;struct tm now;if(getLocalTime(&now,10)){char buf[32];strftime(buf,sizeof(buf),"%Y-%m-%d %H:%M:%S UTC",&now);lastUpdated=buf;}else lastUpdated="Horário indisponível";
  lastUsageStatus="Consulta OK";return true;
}

bool parseWindow(const String &json,const char *key,double &percent,long &resetIn,long &duration,bool &hasDuration,bool &found) {
  String obj;found=jsonObject(json,key,obj);if(!found)return false;double n=0;if(!jsonNumber(obj,"used_percent",n))return false;percent=n;
  double seconds=0;hasDuration=jsonNumber(obj,"limit_window_seconds",seconds);duration=hasDuration?(long)seconds:0;
  double reset=0;if(jsonNumber(obj,"reset_at",reset))resetIn=(long)reset-(long)time(nullptr);else if(jsonNumber(obj,"reset_after_seconds",reset))resetIn=(long)reset;else resetIn=-1;return true;
}
void compactDuration(long seconds,char *out,size_t size) {
  if(seconds<=0){snprintf(out,size,"?");return;}
  if(seconds%86400==0)snprintf(out,size,"%ldd",seconds/86400);
  else if(seconds%3600==0)snprintf(out,size,"%ldh",seconds/3600);
  else if(seconds%60==0)snprintf(out,size,"%ldm",seconds/60);
  else snprintf(out,size,"%lds",seconds);
}
void compactRemaining(long seconds,char *out,size_t size) {
  if(seconds<0){snprintf(out,size,"?");return;}if(seconds==0){snprintf(out,size,"0m");return;}
  long days=seconds/86400,hours=(seconds%86400)/3600,minutes=(seconds%3600)/60;
  if(days)snprintf(out,size,"%ldd%ldh",days,hours);
  else if(hours)snprintf(out,size,"%ldh%02ldm",hours,minutes);
  else snprintf(out,size,"%ldm",minutes);
}
void displayWindowLine(const char *key,const char *prefix,char *line,size_t size) {
  double percent=0;long reset=-1,duration=0;bool hasDuration=false,found=false;
  if(!parseWindow(usageJson,key,percent,reset,duration,hasDuration,found)){snprintf(line,size,"%s indisponivel",prefix);return;}
  char d[8],r[10];compactDuration(hasDuration?duration:0,d,sizeof(d));compactRemaining(reset,r,sizeof(r));
  snprintf(line,size,"%s %.0f%% %s r%s",prefix,percent,d,r);
}
void displayUsageOled() {
  display.clearDisplay();display.setTextSize(1);display.setTextColor(SSD1306_WHITE);display.setCursor(0,0);
  if(!authenticated)display.println(authStatus.startsWith("Erro")?"CHATGPT ERROR":"CHATGPT AUTH");
  else if(lastUsageStatus!="Ainda não consultado"&&lastUsageStatus!="Consulta OK")display.println("CHATGPT ERROR");
  else display.println("CHATGPT OK");
  char line[22];displayWindowLine("primary_window","P",line,sizeof(line));display.println(line);
  displayWindowLine("secondary_window","S",line,sizeof(line));display.println(line);
  if(lastUpdated.length()>=19){display.print("Atual ");display.print(lastUpdated.substring(11,19));display.println(" UTC");}
  else display.println("Aguardando consulta");
  display.display();
}
void displayWifiRetryOled() {
  unsigned long elapsed=wifiAttemptInProgress?millis()-wifiAttemptStartedMs:millis()-lastWifiRetryMs;
  unsigned long interval=wifiAttemptInProgress?WIFI_CONNECT_TIMEOUT_MS:wifiRetryDelayMs;
  unsigned long remainingMs=elapsed>=interval?0:interval-elapsed;
  unsigned long remainingSeconds=(remainingMs+999)/1000;
  char line[22];
  display.clearDisplay();display.setTextSize(1);display.setTextColor(SSD1306_WHITE);display.setCursor(0,0);
  display.println("WI-FI DESCONECTADO");
  uint32_t shownAttempt=wifiRetryCount+(wifiAttemptInProgress?0:1);
  snprintf(line,sizeof(line),wifiAttemptInProgress?"Conectando #%lu":"Proxima #%lu",(unsigned long)shownAttempt);display.println(line);
  if(WiFi.status()==WL_IDLE_STATUS)snprintf(line,sizeof(line),"Status: DHCP pendente");
  else snprintf(line,sizeof(line),"Status: %s",wifiStatusName(WiFi.status()));
  display.println(line);
  const char *timerLabel=wifiAttemptInProgress?(WiFi.status()==WL_IDLE_STATUS?"DHCP em: %lus":"Timeout em: %lus"):"Backoff: %lus";
  snprintf(line,sizeof(line),timerLabel,remainingSeconds);display.println(line);
  display.display();
}
String windowJson(const String &key) {
  double pct=0;long reset=-1,duration=0;bool hasDuration=false,found=false;if(!parseWindow(usageJson,key.c_str(),pct,reset,duration,hasDuration,found))return "null";
  String s="{\"used_percent\":"+String(pct,2);if(hasDuration)s+=",\"window_seconds\":"+String(duration);if(reset>=-1)s+=",\"reset_in_seconds\":"+String(reset);s+="}";return s;
}
String statusJson() {
  return String("{\"wifi\":")+(WiFi.status()==WL_CONNECTED?"true":"false")+",\"ip\":\""+jsonEscape(WiFi.status()==WL_CONNECTED?WiFi.localIP().toString():String(""))+"\"}";
}
String chatStatusJson() {
  return String("{\"authenticated\":")+(authenticated?"true":"false")+",\"status\":\""+jsonEscape(authStatus)+"\",\"last_usage\":\""+jsonEscape(lastUsageStatus)+"\"}";
}
String makeAuthorizationUrl() {
  pendingVerifier=randomUrlToken(32);pendingState=randomUrlToken(32);if(!pendingVerifier.length()||!pendingState.length())return "";
  uint8_t digest[32];if(mbedtls_sha256((const unsigned char*)pendingVerifier.c_str(),pendingVerifier.length(),digest,0)!=0)return "";String challenge=base64Url(digest,sizeof(digest));
  String url=String(OAUTH_AUTHORIZE)+"?response_type=code&client_id="+urlEncode(OAUTH_CLIENT_ID)+"&redirect_uri="+urlEncode(OAUTH_REDIRECT)+"&scope="+urlEncode("openid profile email offline_access")+"&code_challenge="+urlEncode(challenge)+"&code_challenge_method=S256&state="+urlEncode(pendingState)+"&id_token_add_organizations=true&codex_cli_simplified_flow=true";
  return url;
}
bool parseCallback(const String &url,String &code,String &state,String &error) {
  if(!url.startsWith("http://localhost:1455/auth/callback?")){error="Callback inválido: use a URL completa de localhost:1455/auth/callback";return false;}
  int q=url.indexOf('?');String query=url.substring(q+1);int hash=query.indexOf('#');if(hash>=0)query=query.substring(0,hash);
  if(queryValue(query,"error").length()){error="Autorização recusada pelo provedor";return false;}
  code=queryValue(query,"code");state=queryValue(query,"state");if(code.length()==0||state.length()==0){error="Callback sem code ou state";return false;}
  if(state!=pendingState){error="State não confere; callback recusado";return false;}return true;
}
String codeDigest(const String &code) {
  uint8_t digest[32];if(mbedtls_sha256((const unsigned char*)code.c_str(),code.length(),digest,0)!=0)return "";return base64Url(digest,sizeof(digest));
}
void updateOled() {
  if(millis()-lastOledUpdate<2000)return;lastOledUpdate=millis();
  if(WiFi.status()!=WL_CONNECTED){displayWifiRetryOled();return;}
  displayUsageOled();
}

void handleRoot(){if(!localClient()){server.send(403,"text/plain","Local network only");return;}server.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");server.send_P(200,"text/html; charset=utf-8",WEB_PAGE);}
void handleStatus(){if(!guardApi())return;sendJson(200,statusJson());}
void handleChatStatus(){if(!guardApi())return;sendJson(200,chatStatusJson());}
void handleConnect(){if(!guardApi(true))return;String url=makeAuthorizationUrl();if(!url.length()){sendJson(500,"{\"error\":\"Falha ao gerar PKCE\"}");return;}authStatus="Aguardando autorização";sendJson(200,"{\"authorization_url\":\""+jsonEscape(url)+"\"}");}
void handleCallback(){if(!guardApi(true))return;String callback=server.arg("callback"),code,state,error,verifier=pendingVerifier;
  if(!parseCallback(callback,code,state,error)){sendJson(400,"{\"error\":\""+jsonEscape(error)+"\"}");callback="";return;}
  String digest=codeDigest(code);if(!digest.length()||digest==lastConsumedCodeDigest){code="";callback="";sendJson(400,"{\"error\":\"Authorization code já utilizado ou inválido\"}");return;}lastConsumedCodeDigest=digest;
  // Consumir state/verifier antes da troca garante uso único, inclusive em falha.
  pendingState="";pendingVerifier="";callback="";authStatus="Validando autenticação";
  if(!exchangeCode(code,verifier,error)){code="";verifier="";authStatus="Erro OAuth";sendJson(502,"{\"error\":\""+jsonEscape(error)+"\"}");return;}
  code="";verifier="";sendJson(200,"{\"ok\":true,\"message\":\"Autenticação concluída\"}");
}
void handleDisconnect(){if(!guardApi(true))return;pendingState="";pendingVerifier="";clearCredentials();authStatus="Desconectado";showOled("CHATGPT AUTH",WiFi.localIP().toString().c_str());sendJson(200,"{\"ok\":true}");}
void handleUsage(){if(!guardApi())return;String error;if(!fetchUsage(error)){if(error.startsWith("Sessão expirada")||error.startsWith("Renovação recusada")){clearCredentials();authStatus="Erro: sessão expirada";}int httpStatus=error.startsWith("Aguardando sincronizacao")?503:502;sendJson(httpStatus,"{\"error\":\""+jsonEscape(error)+"\"}");return;}
  String body="{\"status\":\""+jsonEscape(lastUsageStatus)+"\",\"updated\":\""+jsonEscape(lastUpdated)+"\",\"primary\":"+windowJson("primary_window")+",\"secondary\":"+windowJson("secondary_window")+"}";sendJson(200,body);
}
void handleNotFound(){server.send(404,"text/plain","Not found");}

void configureWebRoutes() {
  const char *headers[]={"Origin","X-AI-Monitor"};server.collectHeaders(headers,2);
  server.on("/",HTTP_GET,handleRoot);server.on("/api/status",HTTP_GET,handleStatus);server.on("/api/chatgpt/status",HTTP_GET,handleChatStatus);
  server.on("/api/chatgpt/connect",HTTP_POST,handleConnect);server.on("/api/chatgpt/callback",HTTP_POST,handleCallback);server.on("/api/chatgpt/disconnect",HTTP_POST,handleDisconnect);server.on("/api/chatgpt/usage",HTTP_GET,handleUsage);server.onNotFound(handleNotFound);
}

void serviceWiFiAndServer() {
  const wl_status_t status=WiFi.status();
  const bool connected=status==WL_CONNECTED;
  if(connected) {
    wifiRetryDelayMs=WIFI_RETRY_INITIAL_MS;
    wifiRetryCount=0;
    wifiAttemptInProgress=false;
    if(!timeServiceConfigured){configTime(0,0,"pool.ntp.org","time.nist.gov");timeServiceConfigured=true;Serial.printf("[%lu ms] Sincronizacao NTP iniciada\n",millis());}
    if(!wasWifiConnected){logWifiStatus("conectado; IP local obtido");Serial.printf("[%lu ms] IP: %s\n",millis(),WiFi.localIP().toString().c_str());}
    if(!webServerRunning){server.begin();webServerRunning=true;Serial.printf("[%lu ms] server.begin() chamado; teste a porta 80 via /api/status\n",millis());}
    wasWifiConnected=true;
    return;
  }

  if(wasWifiConnected) {
    logWifiStatus("conexao perdida");
    if(webServerRunning){server.stop();webServerRunning=false;Serial.printf("[%lu ms] HTTP server pausado ate o Wi-Fi voltar\n",millis());}
    wasWifiConnected=false;
    lastWifiRetryMs=millis();
    wifiRetryDelayMs=WIFI_RETRY_INITIAL_MS;
    wifiRetryCount=0;
    wifiAttemptInProgress=false;
    timeServiceConfigured=false;
  }

  // WL_IDLE_STATUS can mean association/DHCP is still in progress. Do not
  // restart that negotiation on the short retry backoff; allow a bounded window.
  if(wifiAttemptInProgress) {
    const unsigned long attemptAge=millis()-wifiAttemptStartedMs;
    const bool definiteFailure=status==WL_NO_SSID_AVAIL||status==WL_CONNECT_FAILED||status==WL_CONNECTION_LOST;
    if(!definiteFailure&&attemptAge<WIFI_CONNECT_TIMEOUT_MS)return;
    Serial.printf("[%lu ms] Tentativa Wi-Fi #%lu falhou/expirou; status=%s (%d), duracao=%lu ms\n",
                  millis(),(unsigned long)wifiRetryCount,wifiStatusName(status),(int)status,attemptAge);
    wifiAttemptInProgress=false;
    lastWifiRetryMs=millis();
  }

  if(millis()-lastWifiRetryMs>=wifiRetryDelayMs) {
    const uint32_t nextAttempt=wifiRetryCount+1;
    const unsigned long nextBackoff=min(wifiRetryDelayMs*2,WIFI_RETRY_MAX_MS);
    Serial.printf("[%lu ms] Enviando pedido de reconexao #%lu; status=%s (%d); proximo backoff se falhar=%lu ms\n",
                  millis(),(unsigned long)nextAttempt,wifiStatusName(status),(int)status,nextBackoff);
    const bool requested=WiFi.reconnect();
    wifiRetryCount=nextAttempt;
    wifiAttemptStartedMs=millis();
    lastWifiRetryMs=wifiAttemptStartedMs;
    wifiRetryDelayMs=nextBackoff;
    wifiAttemptInProgress=requested;
    Serial.printf("[%lu ms] Pedido de reconexao %s; aguardando associacao/IP por ate %lu ms\n",
                  millis(),requested?"aceito":"recusado",WIFI_CONNECT_TIMEOUT_MS);
  }
}

void setup() {
  Serial.begin(115200);
  unsigned long serialWaitStarted=millis();while(!Serial&&millis()-serialWaitStarted<2000)delay(10);
  delay(250);Wire.begin();
  if(!display.begin(SSD1306_SWITCHCAPVCC,0x3C)){while(true)delay(1000);}
  Serial.println("AI Usage Monitor: inicializando Wi-Fi (credenciais omitidas)");
  showOled("Iniciando Wi-Fi...");loadCredentials();configureWebRoutes();
  WiFi.mode(WIFI_STA);WiFi.setSleep(false);WiFi.setAutoReconnect(false);
  Serial.println("[Wi-Fi] Tentativa #1 via WiFi.begin; aguardando associacao sem bloquear setup");
  WiFi.begin(WIFI_SSID,WIFI_PASSWORD);
  wifiRetryCount=1;
  wifiAttemptStartedMs=millis();
  wifiAttemptInProgress=true;
  logWifiStatus("tentativa inicial iniciada");
  lastWifiRetryMs=millis();
}
void loop() {
  serviceWiFiAndServer();
  if(webServerRunning)server.handleClient();
  updateOled();
  delay(5);
}
