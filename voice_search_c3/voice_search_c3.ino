// Голосовий пошук для ESP32-C3 Super Mini
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <driver/i2s.h>
#include <vector>

#define I2S_BCK     0
#define I2S_WS      1
#define I2S_SD      3
#define OLED_SDA    4
#define OLED_SCL    5
#define BTN_REC     6
#define BTN_SCROLL  7

#define RATE 16000
const char* LANG = "uk";

U8G2_SSD1306_128X64_NONAME_F_SW_I2C oled(U8G2_R0, OLED_SCL, OLED_SDA, U8X8_PIN_NONE);
Preferences prefs;
WebServer server(80);

String wifiSsid, wifiPass, apiKey;
int16_t* pcm = nullptr;
size_t maxSamples = 0;
std::vector<String> lines;
int scrollPos = 0;

void wrapText(const String& text) {
  lines.clear();
  String line = "", word = "";
  for (size_t i = 0; i <= text.length(); i++) {
    char c = (i < text.length()) ? text[i] : ' ';
    if (c == ' ' || c == '\n') {
      String test = line.length() ? line + " " + word : word;
      if (oled.getUTF8Width(test.c_str()) <= 126) {
        line = test;
      } else {
        lines.push_back(line);
        line = word;
      }
      word = "";
    } else {
      word += c;
    }
  }
  if (line.length()) lines.push_back(line);
}

void draw() {
  oled.clearBuffer();
  for (int i = 0; i < 5; i++) {
    int idx = scrollPos + i;
    if (idx >= (int)lines.size()) break;
    oled.drawUTF8(0, 11 + i * 12, lines[idx].c_str());
  }
  oled.sendBuffer();
}

void show(const String& text) {
  wrapText(text);
  scrollPos = 0;
  draw();
}

void runSetupPortal() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP("VoiceSearch-Setup");
  show("Налаштування: підключись до Wi-Fi VoiceSearch-Setup і відкрий 192.168.4.1");

  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html; charset=utf-8",
      "<meta name=viewport content='width=device-width,initial-scale=1'>"
      "<body style='font-family:sans-serif;max-width:420px;margin:20px auto'>"
      "<h2>Voice Search</h2><form method=POST action=/save>"
      "Wi-Fi (назва):<br><input name=s style='width:100%'><br><br>"
      "Wi-Fi (пароль):<br><input name=p type=password style='width:100%'><br><br>"
      "OpenAI API key:<br><input name=k style='width:100%'><br><br>"
      "<button style='width:100%;padding:12px'>Зберегти</button></form></body>");
  });
  server.on("/save", HTTP_POST, []() {
    prefs.putString("ssid", server.arg("s"));
    prefs.putString("pass", server.arg("p"));
    prefs.putString("key",  server.arg("k"));
    server.send(200, "text/html; charset=utf-8", "<h3>Збережено. Перезапуск...</h3>");
    delay(1000);
    ESP.restart();
  });
  server.begin();
  while (true) server.handleClient();
}

void i2sInit() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  cfg.sample_rate = RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);

  i2s_pin_config_t pins = {};
  pins.bck_io_num = I2S_BCK;
  pins.ws_io_num = I2S_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = I2S_SD;
  i2s_set_pin(I2S_NUM_0, &pins);
}

size_t record() {
  size_t n = 0;
  int32_t tmp[256];
  while (digitalRead(BTN_REC) == LOW && n + 256 <= maxSamples) {
    size_t got = 0;
    i2s_read(I2S_NUM_0, tmp, sizeof(tmp), &got, portMAX_DELAY);
    for (size_t i = 0; i < got / 4; i++) pcm[n++] = (int16_t)(tmp[i] >> 14);
  }
  return n;
}

void normalize(size_t n) {
  int peak = 1;
  for (size_t i = 0; i < n; i++) peak = max(peak, abs((int)pcm[i]));
  float g = min(26000.0f / peak, 30.0f);
  for (size_t i = 0; i < n; i++)
    pcm[i] = constrain((int)(pcm[i] * g), -32768, 32767);
}

void wavHeader(uint8_t* h, uint32_t dataLen) {
  uint32_t fileLen = dataLen + 36, byteRate = RATE * 2, fmtLen = 16, rate = RATE;
  uint16_t fmt = 1, ch = 1, align = 2, bits = 16;
  memcpy(h, "RIFF", 4);  memcpy(h + 4, &fileLen, 4);
  memcpy(h + 8, "WAVEfmt ", 8);  memcpy(h + 16, &fmtLen, 4);
  memcpy(h + 20, &fmt, 2);  memcpy(h + 22, &ch, 2);
  memcpy(h + 24, &rate, 4); memcpy(h + 28, &byteRate, 4);
  memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
  memcpy(h + 36, "data", 4); memcpy(h + 40, &dataLen, 4);
}

String transcribe(size_t samples) {
  WiFiClientSecure c;
  c.setInsecure();
  if (!c.connect("api.openai.com", 443)) return "";

  String b = "----esp32boundary";
  String p1 = "--" + b + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-1\r\n" +
              "--" + b + "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n" + LANG + "\r\n" +
              "--" + b + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\n" +
              "Content-Type: audio/wav\r\n\r\n";
  String p3 = "\r\n--" + b + "--\r\n";
  size_t dataLen = samples * 2;
  size_t total = p1.length() + 44 + dataLen + p3.length();

  c.printf("POST /v1/audio/transcriptions HTTP/1.1\r\nHost: api.openai.com\r\n"
           "Authorization: Bearer %s\r\nContent-Type: multipart/form-data; boundary=%s\r\n"
           "Content-Length: %u\r\nConnection: close\r\n\r\n", apiKey.c_str(), b.c_str(), (unsigned)total);
  c.print(p1);
  uint8_t hdr[44];
  wavHeader(hdr, dataLen);
  c.write(hdr, 44);
  const uint8_t* p = (const uint8_t*)pcm;
  for (size_t i = 0; i < dataLen; i += 1024) c.write(p + i, min((size_t)1024, dataLen - i));
  c.print(p3);

  String resp;
  unsigned long t = millis();
  while ((c.connected() || c.available()) && millis() - t < 20000) {
    while (c.available()) resp += (char)c.read();
  }
  int a = resp.indexOf('{'), z = resp.lastIndexOf('}');
  if (a < 0 || z < 0) return "";
  JsonDocument doc;
  if (deserializeJson(doc, resp.substring(a, z + 1))) return "";
  return doc["text"] | "";
}

String urlEncode(const String& s) {
  String out;
  char buf[4];
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t ch = s[i];
    if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.') out += (char)ch;
    else { snprintf(buf, sizeof(buf), "%%%02X", ch); out += buf; }
  }
  return out;
}

String search(const String& q) {
  WiFiClientSecure c;
  c.setInsecure();
  HTTPClient http;
  String url = String("https://") + LANG + ".wikipedia.org/w/api.php?action=query&generator=search"
               "&gsrlimit=1&prop=extracts&exintro=1&explaintext=1&exchars=500&format=json&gsrsearch=" +
               urlEncode(q);
  http.begin(c, url);
  http.addHeader("User-Agent", "ESP32-VoiceSearch/1.0");
  int code = http.GET();
  if (code != 200) { http.end(); return "Помилка пошуку: " + String(code); }
  String body = http.getString();
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, body)) return "Помилка відповіді";
  JsonObject pages = doc["query"]["pages"];
  for (JsonPair kv : pages) {
    String title = kv.value()["title"] | "";
    String text = kv.value()["extract"] | "";
    return title + ": " + text;
  }
  return "Нічого не знайдено";
}

void setup() {
  pinMode(BTN_REC, INPUT_PULLUP);
  pinMode(BTN_SCROLL, INPUT_PULLUP);

  oled.begin();
  oled.setFont(u8g2_font_6x12_t_cyrillic);

  prefs.begin("vs", false);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  apiKey   = prefs.getString("key", "");

  if (wifiSsid == "" || digitalRead(BTN_REC) == LOW) runSetupPortal();

  maxSamples = RATE * 4;
  pcm = (int16_t*)malloc(maxSamples * 2);
  if (!pcm) { maxSamples = RATE * 3; pcm = (int16_t*)malloc(maxSamples * 2); }

  i2sInit();

  show("Підключаюсь до Wi-Fi...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  unsigned long t = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    if (millis() - t > 20000) { show("Wi-Fi не вдалось. Утримуй REC при ввімкненні для налаштування."); while (true) delay(1000); }
  }
  show("Готово! Утримуй кнопку і говори.");
}

void loop() {
  if (digitalRead(BTN_REC) == LOW) {
    show("Слухаю...");
    size_t n = record();
    if (n < RATE / 4) { show("Занадто коротко"); return; }
    normalize(n);

    show("Розпізнаю...");
    String q = transcribe(n);
    if (q == "") { show("Не вдалось розпізнати"); return; }

    show("Шукаю: " + q);
    String ans = search(q);
    show(q + "\n\n" + ans);
  }

  if (digitalRead(BTN_SCROLL) == LOW) {
    scrollPos++;
    if (scrollPos > (int)lines.size() - 1) scrollPos = 0;
    draw();
    delay(250);
  }
}
