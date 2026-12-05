#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include <Wire.h>

#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#if !defined(CONFIG_IDF_TARGET_ESP32C5)
#error "This sketch requires the ESP32-C5 target."
#endif
#if !defined(ARDUINO_USB_CDC_ON_BOOT) || ARDUINO_USB_CDC_ON_BOOT != 1
#error "Enable USB CDC On Boot: GPIO11 and GPIO12 are used for DMX."
#endif

#include "SparkFun_Qwiic_Keypad_Arduino_Library.h" //Click here to get the library: http://librarymanager/All#SparkFun_keypad
KEYPAD keypad1; //Create instance of this object

//These are the pins for the Sparkfun DMX Shield
constexpr int DMX_ENABLE_PIN = 9;
constexpr int DMX_TX_PIN = 11;
constexpr int DMX_RX_PIN = 12;
constexpr uart_port_t DMX_UART = UART_NUM_1;
constexpr uint8_t SEQUENCE_COUNT = 9;
constexpr uint32_t I2C_FREQUENCY = 400000;
constexpr uint16_t I2C_TIMEOUT_MS = 50;

namespace {

constexpr uint32_t SD_SPI_FREQUENCY = 1000000;

constexpr uint32_t DMX_BAUD = 250000;
constexpr uint8_t DMX_START_CODE = 0x00;
constexpr size_t DMX_CHANNEL_COUNT = 512;
constexpr size_t DMX_FRAME_SIZE = DMX_CHANNEL_COUNT + 1;
constexpr uint32_t BREAK_DURATION_US = 100;
constexpr uint32_t MARK_AFTER_BREAK_US = 12;

constexpr int64_t FRAME_PERIOD_US = 33333;
constexpr uint32_t KEYPAD_POLL_INTERVAL_MS = 5;

struct Sequence {
  uint8_t *data = nullptr;
  uint32_t frameCount = 0;
};

bool sdSpiStarted = false;
HardwareSerial dmxSerial(DMX_UART);
Sequence sequences[SEQUENCE_COUNT];
uint8_t blackoutFrame[DMX_FRAME_SIZE] = {};
int8_t activeSequence = -1;
uint32_t frameIndex = 0;
bool playbackReady = false;
bool keypadReady = false;
bool dmxReady = false;
uint32_t lastKeypadPollMs = 0;
int64_t nextFrameAtUs = 0;

uint8_t *allocateSequence(size_t size) {
  return static_cast<uint8_t *>(
      heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

bool initializeStorage() {
  digitalWrite(SS, HIGH);
  pinMode(SS, OUTPUT);
  pinMode(MISO, INPUT);
  if (!SPI.begin()) {
    Serial.println("ERROR: Could not initialize the onboard SD SPI bus.");
    return false;
  }
  sdSpiStarted = true;
  if (!SD.begin(SS, SPI, SD_SPI_FREQUENCY)) {
    Serial.println("ERROR: Could not initialize or mount the onboard SD card.");
    return false;
  }
  return true;
}

bool finishStorage() {
  if (!sdSpiStarted) {
    Serial.println("ERROR: Cannot release SD MISO; DMX output is disabled.");
    return false;
  }
  SD.end();
  digitalWrite(SS, HIGH);
  pinMode(SS, OUTPUT);
  SPI.beginTransaction(SPISettings(SD_SPI_FREQUENCY, MSBFIRST, SPI_MODE0));
  SPI.transfer(0xFF);
  SPI.endTransaction();
  SPI.end();
  pinMode(MISO, INPUT);
  return true;
}

bool getSequenceSize(const char *fileName, int32_t &fileSize) {
  char path[14];
  snprintf(path, sizeof(path), "/%s", fileName);
  File file = SD.open(path, FILE_READ);
  if (!file || file.isDirectory()) {
    Serial.printf("ERROR: Cannot open %s on the onboard SD card.\n", path);
    return false;
  }
  const size_t size = file.size();
  file.close();
  if (size == 0 || size > INT32_MAX) {
    Serial.printf("ERROR: %s is empty or too large (%lu bytes).\n",
                  path, static_cast<unsigned long>(size));
    return false;
  }
  fileSize = static_cast<int32_t>(size);
  return true;
}

bool readSequence(const char *fileName, uint8_t *data, uint32_t size) {
  char path[14];
  snprintf(path, sizeof(path), "/%s", fileName);
  File file = SD.open(path, FILE_READ);
  if (!file || file.isDirectory()) {
    Serial.printf("ERROR: Cannot reopen %s on the onboard SD card.\n", path);
    return false;
  }
  uint32_t offset = 0;
  while (offset < size) {
    const uint32_t remaining = size - offset;
    const size_t requested = remaining < 4096 ? remaining : 4096;
    const size_t received = file.read(data + offset, requested);
    if (received != requested) {
      Serial.printf("ERROR: Short read of %s at byte %lu (%u of %u bytes).\n",
                    path, static_cast<unsigned long>(offset),
                    static_cast<unsigned>(received),
                    static_cast<unsigned>(requested));
      file.close();
      return false;
    }
    offset += received;
  }
  file.close();
  return true;
}

void logInvalidFrame(const char *fileName, const uint8_t *data,
                     uint32_t fileSize, uint32_t frame) {
  const uint32_t offset = frame * DMX_FRAME_SIZE;
  Serial.printf("ERROR: %s frame %lu start code at byte %lu is 0x%02X; expected 0x00.\n",
                fileName, static_cast<unsigned long>(frame),
                static_cast<unsigned long>(offset),
                static_cast<unsigned>(data[offset]));

  const uint32_t start = offset >= 8 ? offset - 8 : 0;
  const uint32_t end = offset + 8 < fileSize ? offset + 8 : fileSize - 1;
  Serial.printf("Bytes around frame boundary (%lu-%lu):",
                static_cast<unsigned long>(start),
                static_cast<unsigned long>(end));
  for (uint32_t i = start; i <= end; ++i) {
    Serial.printf(" %02X", static_cast<unsigned>(data[i]));
  }
  Serial.println();

  Serial.println("First nonzero bytes (offset: value):");
  uint8_t reported = 0;
  for (uint32_t i = 0; i < fileSize && reported < 12; ++i) {
    if (data[i] != 0) {
      Serial.printf("  %lu: %02X\n", static_cast<unsigned long>(i),
                    static_cast<unsigned>(data[i]));
      ++reported;
    }
  }
}

bool loadSequence(uint8_t index) {
  char fileName[13];
  snprintf(fileName, sizeof(fileName), "b_%03u.bin",
           static_cast<unsigned>(index + 1));

  int32_t fileSize = 0;
  if (!getSequenceSize(fileName, fileSize)) {
    return false;
  }

  if (fileSize % static_cast<int32_t>(DMX_FRAME_SIZE) != 0) {
    Serial.printf(
        "ERROR: %s is %ld bytes; file size must be a multiple of %u.\n",
        fileName, static_cast<long>(fileSize),
        static_cast<unsigned>(DMX_FRAME_SIZE));
    return false;
  }

  auto *data = allocateSequence(static_cast<size_t>(fileSize));
  if (data == nullptr) {
    Serial.printf("ERROR: Not enough usable RAM to load %s (%ld bytes).\n",
                  fileName, static_cast<long>(fileSize));
    return false;
  }

  if (!readSequence(fileName, data, static_cast<uint32_t>(fileSize))) {
    heap_caps_free(data);
    return false;
  }

  const uint32_t frameCount =
      static_cast<uint32_t>(fileSize) / DMX_FRAME_SIZE;
  for (uint32_t frame = 0; frame < frameCount; ++frame) {
    if (data[frame * DMX_FRAME_SIZE] != DMX_START_CODE) {
      logInvalidFrame(fileName, data, static_cast<uint32_t>(fileSize),
                      frame);
      heap_caps_free(data);
      return false;
    }
  }

  sequences[index].data = data;
  sequences[index].frameCount = frameCount;
  Serial.printf("Loaded %s: %lu frames.\n", fileName,
                static_cast<unsigned long>(frameCount));
  Serial.printf("First channel values: first=%u, last=%u.\n",
                static_cast<unsigned>(data[1]),
                static_cast<unsigned>(data[(frameCount - 1) * DMX_FRAME_SIZE + 1]));
  return true;
}

bool loadSequences() {
  uint8_t loadedCount = 0;
  for (uint8_t index = 0; index < SEQUENCE_COUNT; ++index) {
    if (loadSequence(index)) {
      ++loadedCount;
    }
  }

  Serial.printf("Loaded %u of %u sequences.\n",
                static_cast<unsigned>(loadedCount),
                static_cast<unsigned>(SEQUENCE_COUNT));
  return loadedCount > 0;
}


void handleButton(uint8_t button) {
  if (button == '0') {
    activeSequence = -1;
    frameIndex = 0;
    Serial.println("Blackout selected.");
    return;
  }

  if (button < '1' || button > '9') {
    return;
  }

  const int8_t selectedSequence = static_cast<int8_t>(button - '1');
  if (sequences[selectedSequence].data == nullptr ||
      sequences[selectedSequence].frameCount == 0) {
    Serial.printf("Sequence %u is unavailable; playback unchanged.\n",
                  static_cast<unsigned>(selectedSequence + 1));
    return;
  }
  if (selectedSequence == activeSequence) {
    activeSequence = -1;
    frameIndex = 0;
    Serial.println("Playback stopped; blackout selected.");
    return;
  }

  activeSequence = selectedSequence;
  frameIndex = 0;
  Serial.printf("Playing sequence %u.\n",
                static_cast<unsigned>(selectedSequence + 1));
}

void pollKeypad() {
  const uint32_t now = millis();
  if (static_cast<uint32_t>(now - lastKeypadPollMs) <
      KEYPAD_POLL_INTERVAL_MS) {
    return;
  }
  lastKeypadPollMs = now;
  keypad1.updateFIFO();  // necessary for keypad to pull button from stack to readable register
  char button = keypad1.getButton();
  
  if (button == 0) {
    return;
  }
  handleButton(button);
}

bool sendDmxFrame(const uint8_t *frame) {
  if (uart_set_line_inverse(DMX_UART, UART_SIGNAL_TXD_INV) != ESP_OK) {
    Serial.println("ERROR: Could not start DMX break.");
    return false;
  }
  delayMicroseconds(BREAK_DURATION_US);

  if (uart_set_line_inverse(DMX_UART, 0) != ESP_OK) {
    Serial.println("ERROR: Could not end DMX break.");
    return false;
  }
  delayMicroseconds(MARK_AFTER_BREAK_US);

  if (dmxSerial.write(frame, DMX_FRAME_SIZE) != DMX_FRAME_SIZE) {
    Serial.println("ERROR: DMX UART did not accept a complete frame.");
    dmxSerial.flush();
    return false;
  }
  dmxSerial.flush();
  return true;
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(100);

  digitalWrite(SS, HIGH);
  pinMode(SS, OUTPUT);
  if (!Wire.begin()) {
    Serial.println("ERROR: Could not initialize the Qwiic I2C bus.");
    Serial.println("ERROR: DMX output is disabled.");
    return;
  } else {
    Wire.setClock(I2C_FREQUENCY);
    Wire.setTimeOut(I2C_TIMEOUT_MS);
    Serial.printf("Qwiic I2C: %lu Hz, timeout %u ms.\n",
                  static_cast<unsigned long>(I2C_FREQUENCY),
                  static_cast<unsigned>(I2C_TIMEOUT_MS));

    if (initializeStorage() && loadSequences()) {
      playbackReady = true;
    } else {
      Serial.println(
          "ERROR: No sequences loaded; outputs will remain black.");
    }

    keypadReady = keypad1.begin();
    if (!keypadReady) {
      Serial.println(
          "ERROR: Qwiic Keypad not detected; playback is unavailable.");
    }
  }

  if (!finishStorage()) {
    return;
  }
  digitalWrite(DMX_ENABLE_PIN, LOW);
  pinMode(DMX_ENABLE_PIN, OUTPUT);
  dmxSerial.begin(DMX_BAUD, SERIAL_8N2, DMX_RX_PIN, DMX_TX_PIN);
  dmxReady = true;
  digitalWrite(DMX_ENABLE_PIN, HIGH);
  nextFrameAtUs = esp_timer_get_time();

  if (playbackReady && keypadReady) {
    Serial.println("DMX replay ready.");
  } else {
    Serial.println("DMX transmitting blackout; playback is unavailable.");
  }
}

void loop() {
  if (keypadReady && playbackReady) {
    pollKeypad();
  }

  if (!dmxReady) {
    delay(10);
    return;
  }

  const int64_t now = esp_timer_get_time();
  if (now >= nextFrameAtUs) {
    const uint8_t *frame = blackoutFrame;
    if (activeSequence >= 0 && playbackReady) {
      const Sequence &sequence = sequences[activeSequence];
      frame = sequence.data + frameIndex * DMX_FRAME_SIZE;
    }

    if (!sendDmxFrame(frame)) {
      dmxReady = false;
      digitalWrite(DMX_ENABLE_PIN, LOW);
      return;
    }

    if (activeSequence >= 0 && playbackReady) {
      const Sequence &sequence = sequences[activeSequence];
      frameIndex = (frameIndex + 1) % sequence.frameCount;
    }

    const int64_t afterFrame = esp_timer_get_time();
    nextFrameAtUs += FRAME_PERIOD_US;
    if (nextFrameAtUs <= afterFrame) {
      nextFrameAtUs = afterFrame + FRAME_PERIOD_US;
    }
  }

  delay(1);
}
