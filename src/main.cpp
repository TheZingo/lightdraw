#include <Arduino.h>
#include <map>
#include <FastLED.h>
#include <WiFi.h>
// must come before ESPAsyncWebServer.h, which then reuses WebServer's HTTP_GET/HTTP_POST
#include <WiFiManager.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Preferences.h>

#define LED_TYPE WS2812
#define COLOR_ORDER GRB
#define VOLTS 5
// Default limit for the current drawn by the LEDs; can be changed in the page (Color calibration)
#define DEFAULT_MAX_MA 250
#define MIN_MAX_MA 100
#define MAX_MAX_MA 4000
#define NUM_LEDS 50
#define DATA_PIN 12
// Resetting again within this time after boot opens the WiFi setup portal
#define DRD_TIMEOUT_MS 10000
// How long the WiFi setup portal waits for input before the board continues without WiFi
#define PORTAL_TIMEOUT_S 180
// Minimum time between two LED strip refreshes; changes arriving in between are batched
#define SHOW_INTERVAL_MS 15
// Longest accepted web socket message (the page sends batches of LED commands)
#define WS_MAX_MESSAGE 2048
// Longest accepted LED layout (JSON); the settings storage holds strings up to about 4000 bytes
#define LAYOUT_MAX_LENGTH 3500
// Longest accepted color palette (JSON list of "#rrggbb"); the page has 6 colors, about 60 bytes
#define PALETTE_MAX_LENGTH 200
// The drawing is stored this long after the last LED change, so it comes back after a restart.
// Waiting for a pause writes the flash once per drawing session instead of on every stroke.
#define LED_SAVE_DELAY_MS 5000

// Set to 1 to log every LED command on the serial monitor (slows down drawing)
#define LIGHTDRAW_DEBUG 0
#if LIGHTDRAW_DEBUG
#define LOG_DEBUG(...) Serial.printf(__VA_ARGS__)
#else
#define LOG_DEBUG(...)
#endif

// Colors as chosen in the page (screen colors)
CRGBArray<NUM_LEDS> leds;
// What is sent to the strip: leds after gamma correction (white balance and brightness are applied by FastLED)
CRGBArray<NUM_LEDS> ledsOut;
// Set by the web handlers (async_tcp task), consumed by loop(): FastLED.show() is only called from loop()
volatile bool ledsChanged = false;
// Set by setLED() together with the time of the change; loop() stores the drawing once changes have paused
volatile bool ledsUnsaved = false;
volatile uint32_t lastLedChangeMs = 0;

// ---- Color correction: makes the LEDs look like the colors on the screen ----
// Screen colors are gamma encoded (128 looks about 22% bright), LEDs are linear (128 = 50% light).
// Gamma converts between both; white balance evens out the different strength of the red/green/blue LEDs.
struct ColorSettings
{
    float gamma = 2.2f;      // 1.0 = off
    CRGB balance = CRGB(255, 176, 240); // white balance per channel, FastLED's TypicalLEDStrip
    uint8_t brightness = 255;
    uint16_t maxMilliamps = DEFAULT_MAX_MA;
};
ColorSettings colorSettings;         // the active settings, used by loop()
ColorSettings pendingColorSettings;  // changed by the web handlers
volatile bool colorSettingsChanged = false;
portMUX_TYPE colorSettingsLock = portMUX_INITIALIZER_UNLOCKED;
uint8_t gammaTable[256];
CLEDController *ledController = nullptr;

void loadColorSettings(ColorSettings &settings)
{
    Preferences prefs;
    if (prefs.begin("lightdraw", true))
    {
        settings.gamma = prefs.getFloat("gamma", settings.gamma);
        uint32_t balance = prefs.getUInt("balance", ((uint32_t)settings.balance.r << 16) | ((uint32_t)settings.balance.g << 8) | settings.balance.b);
        settings.balance = CRGB(balance);
        settings.brightness = prefs.getUChar("brightness", settings.brightness);
        settings.maxMilliamps = prefs.getUShort("maxma", settings.maxMilliamps);
        prefs.end();
    }
}

void saveColorSettings(const ColorSettings &settings)
{
    Preferences prefs;
    prefs.begin("lightdraw", false);
    prefs.putFloat("gamma", settings.gamma);
    prefs.putUInt("balance", ((uint32_t)settings.balance.r << 16) | ((uint32_t)settings.balance.g << 8) | settings.balance.b);
    prefs.putUChar("brightness", settings.brightness);
    prefs.putUShort("maxma", settings.maxMilliamps);
    prefs.end();
}

// Called from loop(): applies the settings to FastLED
void applyColorSettings(const ColorSettings &settings)
{
    for (int i = 0; i < 256; i++)
    {
        // the "video" variant keeps very dark values from turning off completely
        gammaTable[i] = settings.gamma <= 1.0f ? i : applyGamma_video((uint8_t)i, settings.gamma);
    }
    if (ledController)
    {
        ledController->setCorrection(settings.balance);
    }
    FastLED.setBrightness(settings.brightness);
    FastLED.setMaxPowerInVoltsAndMilliamps(VOLTS, settings.maxMilliamps);
    ledsChanged = true;
}

void showLEDs()
{
    for (int i = 0; i < NUM_LEDS; i++)
    {
        ledsOut[i] = CRGB(gammaTable[leds[i].r], gammaTable[leds[i].g], gammaTable[leds[i].b]);
    }
    FastLED.show();
}

void setLED(int id, int red, int green, int blue)
{
    leds[id] = CRGB(constrain(red, 0, 255), constrain(green, 0, 255), constrain(blue, 0, 255));
    lastLedChangeMs = millis();
    ledsChanged = true;
    ledsUnsaved = true;
}

// The colors last written to NVS, to skip writing the same drawing again
CRGB savedLeds[NUM_LEDS];

// The drawing is kept in NVS as one blob of NUM_LEDS * 3 bytes (r, g, b per LED).
// A blob of another size (e.g. saved with a different NUM_LEDS) is ignored and the LEDs start off.
void loadLEDState()
{
    Preferences prefs;
    if (prefs.begin("lightdraw", true))
    {
        if (prefs.getBytesLength("leds") == sizeof(CRGB) * NUM_LEDS)
        {
            prefs.getBytes("leds", leds.leds, sizeof(CRGB) * NUM_LEDS);
        }
        prefs.end();
    }
    memcpy(savedLeds, leds.leds, sizeof(savedLeds)); // all off if nothing was stored
}

// Called from loop(). The web handlers may change leds while it is copied; such a change sets
// ledsUnsaved again (it is cleared before copying), so it is stored with the next save.
void saveLEDState()
{
    ledsUnsaved = false;
    CRGB current[NUM_LEDS];
    memcpy(current, leds.leds, sizeof(current));
    if (memcmp(current, savedLeds, sizeof(current)) == 0)
    {
        return; // drawn and undone again: nothing to write
    }
    Preferences prefs;
    prefs.begin("lightdraw", false);
    bool ok = prefs.putBytes("leds", current, sizeof(current)) == sizeof(current);
    prefs.end();
    if (ok)
    {
        memcpy(savedLeds, current, sizeof(current));
    }
    else
    {
        Serial.println(F("Could not store the LED colors"));
    }
}

extern const uint8_t files_favicon_start[] asm("_binary_html_favicon_ico_start");
extern const uint8_t files_favicon_end[] asm("_binary_html_favicon_ico_end");
extern const uint8_t files_interface_start[] asm("_binary_html_interface_html_start");
extern const uint8_t files_interface_end[] asm("_binary_html_interface_html_end");

const char *PARAM_ID = "id";
const char *PARAM_RED = "red";
const char *PARAM_GREEN = "green";
const char *PARAM_BLUE = "blue";

// Double reset detection: a flag in flash is set at boot and cleared DRD_TIMEOUT_MS later.
// If it is still set at the next boot, the board was reset again within that time.
bool detectDoubleReset()
{
    Preferences prefs;
    prefs.begin("lightdraw", false);
    bool detected = prefs.getBool("resetflag", false);
    prefs.putBool("resetflag", !detected); // a third reset counts as a new first one
    prefs.end();
    return detected;
}

void clearDoubleReset()
{
    Preferences prefs;
    prefs.begin("lightdraw", false);
    prefs.putBool("resetflag", false);
    prefs.end();
}

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

// Parses one command "id=<n>&r=<0-255>&g=<0-255>&b=<0-255>"; returns false if it is malformed
bool applyCommand(const char *cmd, size_t len)
{
    char buffer[48];
    if (len == 0 || len >= sizeof(buffer))
    {
        return false;
    }
    memcpy(buffer, cmd, len);
    buffer[len] = 0;
    int ledId, red, green, blue, parsed = -1;
    if (sscanf(buffer, "id=%d&r=%d&g=%d&b=%d%n", &ledId, &red, &green, &blue, &parsed) != 4 || parsed != (int)len)
    {
        return false;
    }
    if (ledId < 0 || ledId >= NUM_LEDS)
    {
        Serial.printf("ws: LED index %d out of range\n", ledId);
        return true; // well-formed, just not for this strip
    }
    setLED(ledId, red, green, blue);
    return true;
}

// A message holds one or more commands separated by ';'
bool applyMessage(const String &msg)
{
    const char *text = msg.c_str();
    size_t start = 0;
    while (start < msg.length())
    {
        const char *sep = strchr(text + start, ';');
        size_t end = sep ? (size_t)(sep - text) : msg.length();
        if (end > start && !applyCommand(text + start, end - start))
        {
            return false;
        }
        start = end + 1;
    }
    return true;
}

// Text messages that arrived only partly so far, per client (a frame can be split across TCP packets)
std::map<uint32_t, String> wsPending;

// The web socket stream can get out of step (e.g. a frame header split across packets).
// Everything after that is garbage, so drop the connection; the page reconnects and reloads the LED state.
void resyncClient(AsyncWebSocketClient *client, const char *reason)
{
    Serial.printf("ws[%u] %s, closing connection to resync\n", client->id(), reason);
    wsPending.erase(client->id());
    client->close();
}

// Forward LED changes to the other open pages, so every browser shows the same colors.
// Not back to the sender: it already shows them, and an echo arriving late would undo newer strokes.
void broadcastExcept(AsyncWebSocketClient *sender, const String &msg)
{
    for (AsyncWebSocketClient &other : ws.getClients())
    {
        if (&other != sender && other.status() == WS_CONNECTED)
        {
            other.text(msg);
        }
    }
}

void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len)
{
    if (type == WS_EVT_CONNECT)
    {
        Serial.printf("ws[%s][%u] connect\n", server->url(), client->id());
        // A page that cannot keep up would silently miss changes; closing it makes it reconnect and reload all colors
        client->setCloseClientOnQueueFull(true);
        client->ping();
    }
    else if (type == WS_EVT_DISCONNECT)
    {
        Serial.printf("ws[%s][%u] disconnect\n", server->url(), client->id());
        wsPending.erase(client->id());
    }
    else if (type == WS_EVT_ERROR)
    {
        Serial.printf("ws[%s][%u] error(%u): %s\n", server->url(), client->id(), *((uint16_t *)arg), (char *)data);
    }
    else if (type == WS_EVT_PONG)
    {
        LOG_DEBUG("ws[%s][%u] pong\n", server->url(), client->id());
    }
    else if (type == WS_EVT_DATA)
    {
        if (client->status() != WS_CONNECTED)
        {
            return; // closing after a resync, the rest of the stream is garbage
        }
        AwsFrameInfo *info = (AwsFrameInfo *)arg;
        if (info->opcode >= WS_DISCONNECT && info->opcode <= WS_PONG)
        {
            return; // piece of a control frame split across packets, the library handles it
        }
        uint8_t opcode = (info->opcode == WS_CONTINUATION) ? info->message_opcode : info->opcode;
        if (opcode != WS_TEXT)
        {
            // the page only sends text, anything else means the stream is out of step
            resyncClient(client, "unexpected frame type");
            return;
        }

        String &pending = wsPending[client->id()];
        if (info->index == 0 && info->opcode != WS_CONTINUATION)
        {
            pending = "";
        }
        if (pending.length() + len > WS_MAX_MESSAGE)
        {
            resyncClient(client, "message too long");
            return;
        }
        pending.reserve(pending.length() + len);
        for (size_t i = 0; i < len; i++)
        {
            pending += (char)data[i];
        }

        bool frameComplete = info->index + len >= info->len;
        if (!frameComplete || !info->final)
        {
            return; // wait for the rest of the message
        }

        LOG_DEBUG("ws[%s][%u] %s\n", server->url(), client->id(), pending.c_str());
        bool ok = applyMessage(pending);
        if (ok)
        {
            broadcastExcept(client, pending);
        }
        pending = "";
        if (!ok)
        {
            resyncClient(client, "malformed message");
        }
    }
}

void setup()
{

    delay(3000);
    ledController = &FastLED.addLeds<LED_TYPE, DATA_PIN, COLOR_ORDER>(ledsOut, NUM_LEDS);
    loadColorSettings(colorSettings);
    pendingColorSettings = colorSettings;
    applyColorSettings(colorSettings);
    // show the last drawing right away, also while WiFi connects or the setup portal is open
    loadLEDState();
    showLEDs();

    Serial.begin(115200);

    bool openPortal = detectDoubleReset();

    WiFiManager wifiManager;
    String ssid = "LightDraw_" + String((uint32_t)ESP.getEfuseMac(), HEX);
    const char *password = "light_draw";
    wifiManager.setAPStaticIPConfig(IPAddress(192, 168, 100, 1), IPAddress(192, 168, 100, 1), IPAddress(255, 255, 255, 0));
    wifiManager.setConfigPortalTimeout(PORTAL_TIMEOUT_S);

    bool connected;
    if (openPortal)
    {
        Serial.println(F("Double reset detected, starting WiFi setup portal"));
        connected = wifiManager.startConfigPortal(ssid.c_str(), password);
    }
    else
    {
        // connects with the saved WiFi; opens the setup portal if that fails
        connected = wifiManager.autoConnect(ssid.c_str(), password);
    }
    Serial.println(connected ? F("WiFi connected") : F("Not connected to WiFi but continuing anyway"));

    Serial.print("IP Address: ");
    Serial.println(WiFi.localIP());

    // Sent straight from flash: copying the page into RAM first fails once it is larger than the biggest free memory block
    // (the result is an empty page). embed_txtfiles adds a terminating 0, which is not part of the page.
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  AsyncWebServerResponse *response = request->beginResponse(200, "text/html; charset=utf-8", files_interface_start, files_interface_end - files_interface_start - 1);
                  request->send(response);
              });

    server.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  AsyncWebServerResponse *response = request->beginResponse(200, "image/x-icon", files_favicon_start, files_favicon_end - files_favicon_start);
                  request->send(response);
              });

    server.on("/status", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  AsyncResponseStream *response = request->beginResponseStream("application/json");
                  response->print("{\"data\": [");
                  for (int i = 0; i < NUM_LEDS; i++)
                  {
                      CRGB color = leds[i];
                      response->printf("{\"id\": %i, \"r\": %i, \"g\": %i, \"b\": %i}", i, color.red, color.green, color.blue);
                      if (i != NUM_LEDS - 1)
                      {
                          response->print(",");
                      }
                  }
                  response->print("]}");
                  request->send(response);
              });

    server.on("/led", HTTP_POST, [](AsyncWebServerRequest *request)
              {
                  if (request->hasParam(PARAM_ID, true) && request->hasParam(PARAM_RED, true) && request->hasParam(PARAM_GREEN, true) && request->hasParam(PARAM_BLUE, true))
                  {
                      int ledId = request->getParam(PARAM_ID, true)->value().toInt();
                      int ledRed = request->getParam(PARAM_RED, true)->value().toInt();
                      int ledGreen = request->getParam(PARAM_GREEN, true)->value().toInt();
                      int ledBlue = request->getParam(PARAM_BLUE, true)->value().toInt();
                      if (ledId < 0 || ledId >= NUM_LEDS)
                      {
                          request->send(500, "text/plain", "wrong LED index");
                          return;
                      }
                      if (ledRed < 0 || ledRed > 255)
                      {
                          request->send(500, "text/plain", "wrong red value");
                          return;
                      }
                      if (ledGreen < 0 || ledGreen > 255)
                      {
                          request->send(500, "text/plain", "wrong green value");
                          return;
                      }
                      if (ledBlue < 0 || ledBlue > 255)
                      {
                          request->send(500, "text/plain", "wrong blue value");
                          return;
                      }
                      setLED(ledId, ledRed, ledGreen, ledBlue);
                      broadcastExcept(nullptr, "id=" + String(ledId) + "&r=" + String(leds[ledId].r) + "&g=" + String(leds[ledId].g) + "&b=" + String(leds[ledId].b));
                      request->send(200, "text/plain", "OK");
                  }
                  else
                  {
                      request->send(500, "text/plain", "set LED id, red, blue, green parameter");
                  }
              });
    server.on("/settings", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  AsyncResponseStream *response = request->beginResponseStream("application/json");
                  response->printf("{");
                  response->printf("\"chip id\": \"%s\", ", (const char *)(String((uint32_t)ESP.getEfuseMac(), HEX)).c_str());
                  response->printf("\"ssid\": \"%s\", ", (const char *)WiFi.SSID().c_str());
                  response->printf("\"ip\": \"%s\",", (const char *)WiFi.localIP().toString().c_str());
                  response->printf("\"mac\": \"%s\",", (const char *)WiFi.macAddress().c_str());
                  response->printf("\"uptime\": \"%lu\",", (unsigned long)(esp_timer_get_time() / 1000));
                  response->printf("\"leds\": \"%u\",", NUM_LEDS);
                  response->printf("\"data pin\": \"%u\"", DATA_PIN);
                  response->printf("}");
                  request->send(response);
              });

    // LED positions on the drawing, as mapped with "Map LEDs" in the web page.
    // Stored as JSON text ([[id, x, y], ...]); the page only uses it, the board just keeps it.
    server.on("/layout", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  Preferences prefs;
                  String layout;
                  if (prefs.begin("lightdraw", true))
                  {
                      layout = prefs.getString("layout", "");
                      prefs.end();
                  }
                  if (layout.isEmpty())
                  {
                      request->send(404, "text/plain", "no layout saved");
                      return;
                  }
                  request->send(200, "application/json", layout);
              });

    // POST layout=<json> saves a layout, an empty value goes back to the built-in one
    server.on("/layout", HTTP_POST, [](AsyncWebServerRequest *request)
              {
                  if (!request->hasParam("layout", true))
                  {
                      request->send(400, "text/plain", "set layout parameter");
                      return;
                  }
                  String layout = request->getParam("layout", true)->value();
                  if (layout.length() > LAYOUT_MAX_LENGTH)
                  {
                      request->send(400, "text/plain", "layout too long");
                      return;
                  }
                  Preferences prefs;
                  prefs.begin("lightdraw", false);
                  bool ok = layout.isEmpty() ? (prefs.remove("layout") || !prefs.isKey("layout"))
                                             : prefs.putString("layout", layout) == layout.length();
                  prefs.end();
                  request->send(ok ? 200 : 500, "text/plain", ok ? "OK" : "could not save layout");
              });

    // The page's color palette, so every browser offers the same colors (JSON text ["#rrggbb", ...]).
    // Like the layout the board only keeps it; the page checks it when loading.
    server.on("/palette", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  Preferences prefs;
                  String palette;
                  if (prefs.begin("lightdraw", true))
                  {
                      palette = prefs.getString("palette", "");
                      prefs.end();
                  }
                  if (palette.isEmpty())
                  {
                      request->send(404, "text/plain", "no palette saved");
                      return;
                  }
                  request->send(200, "application/json", palette);
              });

    // POST palette=<json> saves the palette, an empty value goes back to the built-in one
    server.on("/palette", HTTP_POST, [](AsyncWebServerRequest *request)
              {
                  if (!request->hasParam("palette", true))
                  {
                      request->send(400, "text/plain", "set palette parameter");
                      return;
                  }
                  String palette = request->getParam("palette", true)->value();
                  if (palette.length() > PALETTE_MAX_LENGTH)
                  {
                      request->send(400, "text/plain", "palette too long");
                      return;
                  }
                  // it is sent back as JSON to every page: only allow what a list of color strings contains
                  for (size_t i = 0; i < palette.length(); i++)
                  {
                      if (!strchr("[]\",# 0123456789abcdefABCDEF", palette[i]))
                      {
                          request->send(400, "text/plain", "invalid palette");
                          return;
                      }
                  }
                  Preferences prefs;
                  prefs.begin("lightdraw", false);
                  bool ok = palette.isEmpty() ? (prefs.remove("palette") || !prefs.isKey("palette"))
                                              : prefs.putString("palette", palette) == palette.length();
                  prefs.end();
                  request->send(ok ? 200 : 500, "text/plain", ok ? "OK" : "could not save palette");
              });

    // Color correction settings, see ColorSettings
    server.on("/color", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  ColorSettings settings;
                  portENTER_CRITICAL(&colorSettingsLock);
                  settings = pendingColorSettings;
                  portEXIT_CRITICAL(&colorSettingsLock);
                  AsyncResponseStream *response = request->beginResponseStream("application/json");
                  response->printf("{\"gamma\": %.2f, \"red\": %u, \"green\": %u, \"blue\": %u, \"brightness\": %u, \"maxMilliamps\": %u, \"leds\": %u}",
                                   settings.gamma, settings.balance.r, settings.balance.g, settings.balance.b,
                                   settings.brightness, settings.maxMilliamps, NUM_LEDS);
                  request->send(response);
              });

    // POST any of gamma, red, green, blue, brightness, maxMilliamps: applied immediately.
    // save=1 also stores them, otherwise they are lost at the next restart (used for live preview).
    server.on("/color", HTTP_POST, [](AsyncWebServerRequest *request)
              {
                  ColorSettings settings;
                  portENTER_CRITICAL(&colorSettingsLock);
                  settings = pendingColorSettings;
                  portEXIT_CRITICAL(&colorSettingsLock);
                  if (request->hasParam("gamma", true))
                  {
                      settings.gamma = constrain(request->getParam("gamma", true)->value().toFloat(), 1.0f, 3.5f);
                  }
                  if (request->hasParam("red", true))
                  {
                      settings.balance.r = constrain(request->getParam("red", true)->value().toInt(), 0, 255);
                  }
                  if (request->hasParam("green", true))
                  {
                      settings.balance.g = constrain(request->getParam("green", true)->value().toInt(), 0, 255);
                  }
                  if (request->hasParam("blue", true))
                  {
                      settings.balance.b = constrain(request->getParam("blue", true)->value().toInt(), 0, 255);
                  }
                  if (request->hasParam("brightness", true))
                  {
                      settings.brightness = constrain(request->getParam("brightness", true)->value().toInt(), 1, 255);
                  }
                  if (request->hasParam("maxMilliamps", true))
                  {
                      settings.maxMilliamps = constrain(request->getParam("maxMilliamps", true)->value().toInt(), MIN_MAX_MA, MAX_MAX_MA);
                  }
                  portENTER_CRITICAL(&colorSettingsLock);
                  pendingColorSettings = settings;
                  colorSettingsChanged = true;
                  portEXIT_CRITICAL(&colorSettingsLock);
                  if (request->hasParam("save", true) && request->getParam("save", true)->value() == "1")
                  {
                      saveColorSettings(settings);
                  }
                  request->send(200, "text/plain", "OK");
              });

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);

    DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");

    server.begin();
}

void loop()
{
    static uint32_t lastShow = 0;
    static uint32_t lastCleanup = 0;
    uint32_t now = millis();

    if (colorSettingsChanged)
    {
        portENTER_CRITICAL(&colorSettingsLock);
        colorSettings = pendingColorSettings;
        colorSettingsChanged = false;
        portEXIT_CRITICAL(&colorSettingsLock);
        applyColorSettings(colorSettings);
    }

    if (ledsChanged && now - lastShow >= SHOW_INTERVAL_MS)
    {
        ledsChanged = false;
        lastShow = now;
        showLEDs();
    }

    if (now - lastCleanup >= 1000)
    {
        lastCleanup = now;
        ws.cleanupClients();
    }

    // signed: the handlers may set lastLedChangeMs after now was read
    if (ledsUnsaved && (int32_t)(now - lastLedChangeMs) >= LED_SAVE_DELAY_MS)
    {
        saveLEDState();
    }

    static bool doubleResetCleared = false;
    if (!doubleResetCleared && now >= DRD_TIMEOUT_MS)
    {
        doubleResetCleared = true;
        clearDoubleReset();
    }

    delay(1);
}
