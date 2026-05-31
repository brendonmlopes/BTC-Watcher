#include <Arduino.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Wire.h>

#include "config.h"

namespace {
constexpr uint8_t SCREEN_WIDTH = 128;
constexpr uint8_t SCREEN_HEIGHT = 64;
constexpr int8_t OLED_RESET = -1;
constexpr uint8_t OLED_ADDR = 0x3C;

constexpr uint8_t I2C_SDA_PIN = 21;
constexpr uint8_t I2C_SCL_PIN = 22;

constexpr unsigned long SCREEN_ROTATE_MS = 6000;
constexpr unsigned long API_REFRESH_MS = 60000;
constexpr unsigned long WIFI_CONNECT_TIMEOUT_MS = 20000;
constexpr uint8_t SCREEN_ANIMATION_STEPS = 30;
constexpr unsigned long SCREEN_ANIMATION_STEP_MS = 20;
constexpr int8_t PIXEL_IMPULSE_RANGE = 1;
constexpr uint8_t PIXEL_SPAWN_WINDOW = 5;
constexpr size_t PRICE_HISTORY_POINTS = 24 * 60;

constexpr double SATOSHIS_PER_BTC = 100000000.0;
constexpr size_t MAX_LIT_PIXELS = SCREEN_WIDTH * SCREEN_HEIGHT / 4;

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

enum class ScreenMode : uint8_t {
  Price,
  BalanceBtc,
  BalanceUsd,
  PriceGraph,
};

struct WalletData {
  double btcPriceUsd = 0.0;
  double balanceBtc = 0.0;
  double balanceUsd = 0.0;
  float priceHistoryUsd[PRICE_HISTORY_POINTS] = {};
  size_t priceHistoryStart = 0;
  size_t priceHistoryCount = 0;
  bool hasPrice = false;
  bool hasBalance = false;
  bool hasPriceHistory = false;
  String lastError;
  unsigned long lastRefreshMs = 0;
};

WalletData walletData;
ScreenMode currentScreen = ScreenMode::Price;
unsigned long lastScreenSwitchMs = 0;
unsigned long lastApiRefreshAttemptMs = 0;

struct PixelPoint {
  uint8_t x;
  uint8_t y;
};

PixelPoint oldPixels[MAX_LIT_PIXELS];
PixelPoint newPixels[MAX_LIT_PIXELS];
PixelPoint particleTargets[MAX_LIT_PIXELS];
int8_t particleImpulseX[MAX_LIT_PIXELS];
int8_t particleImpulseY[MAX_LIT_PIXELS];
}  // namespace

static void drawCenteredText(const String &text, int16_t y, uint8_t size) {
  int16_t x1;
  int16_t y1;
  uint16_t w;
  uint16_t h;

  display.setTextSize(size);
  display.getTextBounds(text, 0, y, &x1, &y1, &w, &h);
  int16_t x = (SCREEN_WIDTH - static_cast<int16_t>(w)) / 2;
  if (x < 0) {
    x = 0;
  }
  display.setCursor(x, y);
  display.print(text);
}

static void drawCenteredValue(const String &text, int16_t y) {
  uint8_t size = text.length() > 10 ? 1 : 2;
  drawCenteredText(text, y, size);
}

static void showStatus(const String &line1, const String &line2 = "", const String &line3 = "") {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  drawCenteredText(line1, 6, 1);
  if (!line2.isEmpty()) {
    drawCenteredText(line2, 24, 1);
  }
  if (!line3.isEmpty()) {
    drawCenteredText(line3, 42, 1);
  }

  display.display();
}

static bool connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long startMs = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startMs < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
  }

  return WiFi.status() == WL_CONNECTED;
}

static bool httpGetJson(const String &url, JsonDocument &doc, String &errorOut) {
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, url)) {
    errorOut = "HTTP begin failed";
    return false;
  }

  http.setTimeout(12000);
  int code = http.GET();
  if (code <= 0) {
    errorOut = "HTTP GET failed";
    http.end();
    return false;
  }

  if (code != HTTP_CODE_OK) {
    errorOut = "HTTP " + String(code);
    http.end();
    return false;
  }

  DeserializationError jsonError = deserializeJson(doc, http.getStream());
  http.end();
  if (jsonError) {
    errorOut = "JSON parse failed";
    return false;
  }

  return true;
}

static bool fetchBitcoinPriceUsd(double &priceUsd, String &errorOut) {
  JsonDocument doc;
  if (!httpGetJson("https://api.coinbase.com/v2/prices/BTC-USD/spot", doc, errorOut)) {
    return false;
  }

  const char *amount = doc["data"]["amount"];
  if (amount == nullptr) {
    errorOut = "Price missing";
    return false;
  }

  priceUsd = String(amount).toDouble();
  return priceUsd > 0.0;
}

static size_t getPriceHistoryIndex(size_t logicalIndex) {
  return (walletData.priceHistoryStart + logicalIndex) % PRICE_HISTORY_POINTS;
}

static float getPriceHistoryValue(size_t logicalIndex) {
  return walletData.priceHistoryUsd[getPriceHistoryIndex(logicalIndex)];
}

static void appendPriceHistorySample(float priceUsd) {
  if (walletData.priceHistoryCount < PRICE_HISTORY_POINTS) {
    walletData.priceHistoryUsd[getPriceHistoryIndex(walletData.priceHistoryCount)] = priceUsd;
    ++walletData.priceHistoryCount;
  } else {
    walletData.priceHistoryUsd[walletData.priceHistoryStart] = priceUsd;
    walletData.priceHistoryStart = (walletData.priceHistoryStart + 1) % PRICE_HISTORY_POINTS;
  }

  walletData.hasPriceHistory = walletData.priceHistoryCount >= 2;
}

static bool fetchWalletBalanceBtc(double &balanceBtc, String &errorOut) {
  JsonDocument doc;
  const String url = String("https://mempool.space/api/address/") + BTC_ADDRESS;
  if (!httpGetJson(url, doc, errorOut)) {
    return false;
  }

  const int64_t fundedConfirmed = doc["chain_stats"]["funded_txo_sum"] | 0LL;
  const int64_t spentConfirmed = doc["chain_stats"]["spent_txo_sum"] | 0LL;
  const int64_t fundedMempool = doc["mempool_stats"]["funded_txo_sum"] | 0LL;
  const int64_t spentMempool = doc["mempool_stats"]["spent_txo_sum"] | 0LL;

  const int64_t totalSats =
      fundedConfirmed - spentConfirmed + fundedMempool - spentMempool;

  balanceBtc = static_cast<double>(totalSats) / SATOSHIS_PER_BTC;
  return true;
}

static void refreshWalletData() {
  walletData.lastError = "";

  if (WiFi.status() != WL_CONNECTED && !connectWifi()) {
    walletData.lastError = "WiFi failed";
    return;
  }

  double newPrice = 0.0;
  double newBalance = 0.0;
  String error;

  if (!fetchBitcoinPriceUsd(newPrice, error)) {
    walletData.lastError = error;
    walletData.hasPrice = false;
    walletData.hasBalance = false;
    return;
  }

  walletData.btcPriceUsd = newPrice;
  walletData.hasPrice = true;
  appendPriceHistorySample(static_cast<float>(newPrice));

  if (!fetchWalletBalanceBtc(newBalance, error)) {
    walletData.lastError = error;
    walletData.hasBalance = false;
    return;
  }
  walletData.balanceBtc = newBalance;
  walletData.balanceUsd = newPrice * newBalance;
  walletData.hasBalance = true;
  walletData.lastRefreshMs = millis();
}

static String formatUsd(double value, uint8_t decimals) {
  String out = String(value, static_cast<unsigned int>(decimals));
  if (value >= 1000.0) {
    int dot = out.indexOf('.');
    if (dot == -1) {
      dot = out.length();
    }
    for (int i = dot - 3; i > 0; i -= 3) {
      out = out.substring(0, i) + "," + out.substring(i);
    }
  }
  return "$" + out;
}

static void renderPriceScreen(bool present = true) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  drawCenteredText("BTC PRICE", 0, 1);
  if (!walletData.hasPrice) {
    drawCenteredText("No price data", 24, 1);
  } else {
    drawCenteredValue(formatUsd(walletData.btcPriceUsd, 2), 22);
  }
  if (present) {
    display.display();
  }
}

static void renderBalanceBtcScreen(bool present = true) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  drawCenteredText("WALLET BTC", 0, 1);
  if (!walletData.hasBalance) {
    drawCenteredText("No balance data", 24, 1);
  } else {
    drawCenteredValue(String(walletData.balanceBtc, 8), 22);
  }
  if (present) {
    display.display();
  }
}

static void renderBalanceUsdScreen(bool present = true) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  drawCenteredText("WALLET USD", 0, 1);
  if (!walletData.hasBalance || !walletData.hasPrice) {
    drawCenteredText("No USD value", 24, 1);
  } else {
    drawCenteredValue(formatUsd(walletData.balanceUsd, 2), 22);
  }
  if (present) {
    display.display();
  }
}

static void renderPriceGraphScreen(bool present = true) {
  constexpr int16_t graphLeft = 6;
  constexpr int16_t graphTop = 14;
  constexpr int16_t graphWidth = 116;
  constexpr int16_t graphHeight = 40;
  constexpr int16_t graphBottom = graphTop + graphHeight - 1;
  constexpr int16_t graphInnerWidth = graphWidth - 2;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  drawCenteredText("BTC 24H", 0, 1);
  if (!walletData.hasPriceHistory || walletData.priceHistoryCount < 2) {
    drawCenteredText("No graph data", 24, 1);
    if (present) {
      display.display();
    }
    return;
  }

  display.drawRect(graphLeft, graphTop, graphWidth, graphHeight, SSD1306_WHITE);

  float minPrice = getPriceHistoryValue(0);
  float maxPrice = minPrice;
  for (size_t i = 1; i < walletData.priceHistoryCount; ++i) {
    const float price = getPriceHistoryValue(i);
    if (price < minPrice) {
      minPrice = price;
    }
    if (price > maxPrice) {
      maxPrice = price;
    }
  }

  const float span = maxPrice - minPrice;
  const size_t sampleCount = walletData.priceHistoryCount;
  const size_t plottedPoints = sampleCount <= static_cast<size_t>(graphInnerWidth)
                                   ? sampleCount
                                   : static_cast<size_t>(graphInnerWidth);
  const size_t lastPointIndex = plottedPoints - 1;

  for (size_t i = 0; i < plottedPoints; ++i) {
    const size_t historyIndex =
        sampleCount <= static_cast<size_t>(graphInnerWidth)
            ? i
            : (i * (sampleCount - 1)) / lastPointIndex;
    const float price = getPriceHistoryValue(historyIndex);
    const int16_t x = graphLeft + 1 + static_cast<int16_t>(i);

    int16_t y = graphTop + (graphHeight / 2);
    if (span > 0.0f) {
      const float normalized = (price - minPrice) / span;
      y = graphBottom - 1 -
          static_cast<int16_t>(lroundf(normalized * static_cast<float>(graphHeight - 3)));
    }

    y = constrain(y, graphTop + 1, graphBottom - 1);

    if (i > 0) {
      const size_t previousHistoryIndex =
          sampleCount <= static_cast<size_t>(graphInnerWidth)
              ? (i - 1)
              : ((i - 1) * (sampleCount - 1)) / lastPointIndex;
      const float previousPrice = getPriceHistoryValue(previousHistoryIndex);
      const int16_t previousX = graphLeft + static_cast<int16_t>(i);

      int16_t previousY = graphTop + (graphHeight / 2);
      if (span > 0.0f) {
        const float previousNormalized = (previousPrice - minPrice) / span;
        previousY = graphBottom - 1 - static_cast<int16_t>(
                                          lroundf(previousNormalized *
                                                  static_cast<float>(graphHeight - 3)));
      }

      previousY = constrain(previousY, graphTop + 1, graphBottom - 1);
      display.drawLine(previousX, previousY, x, y, SSD1306_WHITE);
    }
  }

  display.setTextSize(1);
  display.setCursor(0, 56);
  const size_t spanMinutes = sampleCount > 0 ? sampleCount - 1 : 0;
  if (spanMinutes < 60) {
    display.print(String(spanMinutes));
    display.print("m");
  } else {
    display.print(String(spanMinutes / 60));
    display.print("h");
  }

  display.setCursor(88, 56);
  display.print(String(walletData.btcPriceUsd / 1000.0, 1));
  display.print("k");

  if (present) {
    display.display();
  }
}

static void drawScreenContents(ScreenMode mode, bool present = true) {
  switch (mode) {
    case ScreenMode::Price:
      renderPriceScreen(present);
      break;
    case ScreenMode::BalanceBtc:
      renderBalanceBtcScreen(present);
      break;
    case ScreenMode::BalanceUsd:
      renderBalanceUsdScreen(present);
      break;
    case ScreenMode::PriceGraph:
      renderPriceGraphScreen(present);
      break;
  }
}

static void renderCurrentScreen() {
  if (!walletData.lastError.isEmpty() && !walletData.hasPrice) {
    showStatus("Data refresh failed", walletData.lastError);
    return;
  }

  drawScreenContents(currentScreen);
}

static bool isPixelSet(const uint8_t *buffer, uint8_t x, uint8_t y) {
  const size_t index = x + (y / 8) * SCREEN_WIDTH;
  return (buffer[index] & (1U << (y & 7))) != 0;
}

static size_t captureLitPixels(const uint8_t *buffer, PixelPoint *pixels, size_t capacity) {
  size_t count = 0;
  for (uint8_t y = 0; y < SCREEN_HEIGHT && count < capacity; ++y) {
    for (uint8_t x = 0; x < SCREEN_WIDTH && count < capacity; ++x) {
      if (isPixelSet(buffer, x, y)) {
        pixels[count++] = PixelPoint{x, y};
      }
    }
  }
  return count;
}

static void shufflePixels(PixelPoint *pixels, size_t count) {
  if (count < 2) {
    return;
  }

  for (size_t i = count - 1; i > 0; --i) {
    const size_t j = static_cast<size_t>(random(static_cast<long>(i + 1)));
    const PixelPoint temp = pixels[i];
    pixels[i] = pixels[j];
    pixels[j] = temp;
  }
}

static float easeOutCubic(float t) {
  const float oneMinusT = 1.0f - t;
  return 1.0f - (oneMinusT * oneMinusT * oneMinusT);
}

static float easeInOutCubic(float t) {
  if (t < 0.5f) {
    return 4.0f * t * t * t;
  }
  const float f = -2.0f * t + 2.0f;
  return 1.0f - ((f * f * f) / 2.0f);
}

static void animateScreenTransition(ScreenMode nextScreen) {
  if (!walletData.lastError.isEmpty() && !walletData.hasPrice) {
    currentScreen = nextScreen;
    renderCurrentScreen();
    return;
  }

  uint8_t oldBuffer[SCREEN_WIDTH * SCREEN_HEIGHT / 8];
  uint8_t newBuffer[SCREEN_WIDTH * SCREEN_HEIGHT / 8];

  drawScreenContents(currentScreen, false);
  memcpy(oldBuffer, display.getBuffer(), sizeof(oldBuffer));

  drawScreenContents(nextScreen, false);
  memcpy(newBuffer, display.getBuffer(), sizeof(newBuffer));

  size_t oldCount = captureLitPixels(oldBuffer, oldPixels, MAX_LIT_PIXELS);
  size_t newCount = captureLitPixels(newBuffer, newPixels, MAX_LIT_PIXELS);
  shufflePixels(newPixels, newCount);

  for (size_t i = 0; i < oldCount; ++i) {
    particleTargets[i] = newCount > 0
                             ? newPixels[i % newCount]
                             : oldPixels[i];
    particleImpulseX[i] =
        static_cast<int8_t>(random(-PIXEL_IMPULSE_RANGE, PIXEL_IMPULSE_RANGE + 1));
    particleImpulseY[i] =
        static_cast<int8_t>(random(-PIXEL_IMPULSE_RANGE, PIXEL_IMPULSE_RANGE + 1));
  }

  for (uint8_t step = 0; step <= SCREEN_ANIMATION_STEPS; ++step) {
    display.clearDisplay();
    const float progress =
        static_cast<float>(step) / static_cast<float>(SCREEN_ANIMATION_STEPS);

    for (size_t i = 0; i < oldCount; ++i) {
      const PixelPoint start = oldPixels[i];
      const PixelPoint target = particleTargets[i];
      const int8_t impulseX = particleImpulseX[i];
      const int8_t impulseY = particleImpulseY[i];

      const float settle = easeInOutCubic(progress);
      const float originWeight = 1.0f - settle;
      const float targetWeight = settle;
      const float impulseWeight = 4.0f * settle * (1.0f - settle);

      const float xFloat = (static_cast<float>(start.x) * originWeight) +
                           (static_cast<float>(target.x) * targetWeight) +
                           (static_cast<float>(impulseX) * impulseWeight);
      const float yFloat = (static_cast<float>(start.y) * originWeight) +
                           (static_cast<float>(target.y) * targetWeight) +
                           (static_cast<float>(impulseY) * impulseWeight);
      const int16_t x = static_cast<int16_t>(lroundf(xFloat));
      const int16_t y = static_cast<int16_t>(lroundf(yFloat));

      if (x >= 0 && x < SCREEN_WIDTH && y >= 0 && y < SCREEN_HEIGHT) {
        display.drawPixel(x, y, SSD1306_WHITE);
      }
    }

    if (newCount > oldCount) {
      const size_t extraCount = newCount - oldCount;
      for (size_t i = 0; i < extraCount; ++i) {
        const PixelPoint target = newPixels[oldCount + i];
        const uint8_t revealFrame =
            SCREEN_ANIMATION_STEPS > PIXEL_SPAWN_WINDOW
                ? SCREEN_ANIMATION_STEPS - PIXEL_SPAWN_WINDOW +
                      static_cast<uint8_t>(i % PIXEL_SPAWN_WINDOW)
                : 0;
        if (step >= revealFrame) {
          display.drawPixel(target.x, target.y, SSD1306_WHITE);
        }
      }
    }

    display.display();
    delay(SCREEN_ANIMATION_STEP_MS);
  }

  currentScreen = nextScreen;
  drawScreenContents(currentScreen);
}

void setup() {
  Serial.begin(115200);
  randomSeed(static_cast<uint32_t>(micros()));

  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    for (;;) {
      delay(1000);
    }
  }

  showStatus("Bitcoin watcher", "Connecting WiFi...");

  if (connectWifi()) {
    showStatus("WiFi connected", WiFi.localIP().toString());
  } else {
    showStatus("WiFi failed", "Will retry");
  }

  refreshWalletData();
  renderCurrentScreen();
  lastScreenSwitchMs = millis();
  lastApiRefreshAttemptMs = millis();
}

void loop() {
  const unsigned long now = millis();

  if (now - lastApiRefreshAttemptMs >= API_REFRESH_MS) {
    refreshWalletData();
    lastApiRefreshAttemptMs = now;
    renderCurrentScreen();
  }

  if (now - lastScreenSwitchMs >= SCREEN_ROTATE_MS) {
    ScreenMode nextScreen = currentScreen;
    switch (currentScreen) {
      case ScreenMode::Price:
        nextScreen = ScreenMode::BalanceBtc;
        break;
      case ScreenMode::BalanceBtc:
        nextScreen = ScreenMode::BalanceUsd;
        break;
      case ScreenMode::BalanceUsd:
        nextScreen = ScreenMode::PriceGraph;
        break;
      case ScreenMode::PriceGraph:
        nextScreen = ScreenMode::Price;
        break;
    }
    lastScreenSwitchMs = now;
    animateScreenTransition(nextScreen);
  }

  if (WiFi.status() != WL_CONNECTED) {
    connectWifi();
  }

  delay(50);
}
