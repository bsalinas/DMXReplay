#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include <Wire.h>

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "soc/uart_reg.h"
#include "RecordingState.h"

#if !defined(CONFIG_IDF_TARGET_ESP32C5)
#error "This sketch requires the ESP32-C5 target."
#endif
#if !defined(ARDUINO_USB_CDC_ON_BOOT) || ARDUINO_USB_CDC_ON_BOOT != 1
#error "Enable USB CDC On Boot: GPIO11 and GPIO12 are used for DMX."
#endif

#include "SparkFun_Qwiic_Keypad_Arduino_Library.h" //Click here to get the library: http://librarymanager/All#SparkFun_keypad
KEYPAD keypad1; //Create instance of this object

constexpr int DMX_ENABLE_PIN = 1;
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
constexpr size_t RX_SPAN_SIZE = DMX_FRAME_SIZE + 1;
constexpr int RX_BUFFER_SIZE = 4096;
constexpr int RX_EVENT_QUEUE_SIZE = 128;
constexpr uint32_t RECORDING_GROWTH_FRAMES = 32;

struct Sequence {
  uint8_t *data = nullptr;
  uint32_t frameCount = 0;
};

enum class Mode { Playback, Recording, SavePending, AwaitPlayback };

bool sdSpiStarted = false;
HardwareSerial dmxSerial(DMX_UART);
Sequence sequences[SEQUENCE_COUNT];
uint8_t blackoutFrame[DMX_FRAME_SIZE] = {};
int8_t activeSequence = -1;
uint32_t frameIndex = 0;
bool playbackReady = false;
bool keypadReady = false;
bool dmxReady = false;
Mode mode = Mode::Playback;
Sequence recordings[SEQUENCE_COUNT];
uint8_t *captureData = nullptr;
uint32_t captureFrames = 0;
uint32_t captureCapacity = 0;
RecordingState recordingState;
QueueHandle_t rxEvents = nullptr;
uint8_t rxFrame[RX_SPAN_SIZE];
size_t rxFrameBytes = 0;
bool rxSynchronized = false;
bool rxSpanError = false;
uint32_t invalidRxSpans = 0;
uint32_t lastRxReportMs = 0;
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
  sdSpiStarted = false;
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

void discardCapture(const char *reason) {
  if (recordingState.activeButton() != 0) {
    Serial.printf("ERROR: Recording button %u discarded: %s\n",
                  static_cast<unsigned>(recordingState.activeButton()), reason);
  }
  heap_caps_free(captureData);
  captureData = nullptr;
  captureFrames = 0;
  captureCapacity = 0;
  recordingState.abort();
}

void finishCapture(uint8_t button) {
  if (button == 0 || captureFrames == 0) {
    heap_caps_free(captureData);
    captureData = nullptr;
    captureFrames = 0;
    captureCapacity = 0;
    return;
  }
  Sequence &recording = recordings[button - 1];
  heap_caps_free(recording.data);
  recording.data = captureData;
  recording.frameCount = captureFrames;
  Serial.printf("Recorded button %u: %lu frames in PSRAM.\n",
                static_cast<unsigned>(button),
                static_cast<unsigned long>(captureFrames));
  captureData = nullptr;
  captureFrames = 0;
  captureCapacity = 0;
}

bool appendCapture(const uint8_t *frame) {
  if (captureFrames == captureCapacity) {
    if (captureCapacity > UINT32_MAX - RECORDING_GROWTH_FRAMES ||
        static_cast<size_t>(captureCapacity + RECORDING_GROWTH_FRAMES) >
            SIZE_MAX / DMX_FRAME_SIZE) {
      discardCapture("recording size limit reached");
      return false;
    }
    const uint32_t capacity = captureCapacity + RECORDING_GROWTH_FRAMES;
    void *data = heap_caps_realloc(captureData,
                                  static_cast<size_t>(capacity) * DMX_FRAME_SIZE,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data == nullptr) {
      discardCapture("not enough PSRAM");
      return false;
    }
    captureData = static_cast<uint8_t *>(data);
    captureCapacity = capacity;
  }
  memcpy(captureData + static_cast<size_t>(captureFrames) * DMX_FRAME_SIZE,
         frame, DMX_FRAME_SIZE);
  ++captureFrames;
  return true;
}

void processReceivedSpan() {
  if (!validRecordingSpan(rxFrame, rxFrameBytes, rxSpanError)) {
    ++invalidRxSpans;
    discardCapture("invalid or errored DMX span");
    recordingState.reset();
    return;
  }
  const uint8_t previousButton = recordingState.activeButton();
  const RecordingTransition transition = recordingState.observe(rxFrame[513]);
  if (transition.finish) {
    finishCapture(previousButton);
  }
  if (transition.startButton != 0) {
    Serial.printf("Recording button %u.\n", static_cast<unsigned>(transition.startButton));
  }
  if (recordingState.activeButton() != 0) {
    appendCapture(rxFrame + 1);
  }
}

bool recoverReceiver(const char *reason) {
  discardCapture(reason);
  rxSynchronized = false;
  rxFrameBytes = 0;
  rxSpanError = false;
  recordingState.reset();
  const esp_err_t err = uart_flush_input(DMX_UART);
  if (err != ESP_OK) {
    Serial.printf("ERROR: UART receive recovery failed: %s\n", esp_err_to_name(err));
    return false;
  }
  xQueueReset(rxEvents);
  return true;
}

void serviceReceiver() {
  uart_event_t event;
  uint8_t chunk[128];
  if (uxQueueSpacesAvailable(rxEvents) == 0) {
    Serial.println("ERROR: UART event queue full; recording may have lost events.");
    if (!recoverReceiver("UART event queue full")) {
      mode = Mode::SavePending;
    }
    return;
  }
  while (mode == Mode::Recording && xQueueReceive(rxEvents, &event, 0) == pdTRUE) {
    switch (event.type) {
      case UART_BREAK:
        if (rxSynchronized) {
          processReceivedSpan();
        }
        rxSynchronized = true;
        rxFrameBytes = 0;
        rxSpanError = false;
        break;
      case UART_DATA: {
        size_t remaining = event.size;
        while (remaining > 0) {
          const size_t requested = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
          const int count = uart_read_bytes(DMX_UART, chunk, requested, 0);
          if (count <= 0 || static_cast<size_t>(count) > requested) {
            if (!recoverReceiver("UART read failed")) {
              mode = Mode::SavePending;
            }
            break;
          }
          remaining -= static_cast<size_t>(count);
          if (rxSynchronized) {
            for (int i = 0; i < count; ++i) {
              if (rxFrameBytes < sizeof(rxFrame)) {
                rxFrame[rxFrameBytes] = chunk[i];
              }
              if (rxFrameBytes <= RX_SPAN_SIZE) {
                ++rxFrameBytes;
              }
            }
          }
        }
        break;
      }
      case UART_FRAME_ERR:
      case UART_PARITY_ERR:
        Serial.println("ERROR: UART framing or parity error during recording.");
        discardCapture("UART framing or parity error");
        recordingState.reset();
        rxSpanError = true;
        break;
      case UART_FIFO_OVF:
      case UART_BUFFER_FULL:
        Serial.println("ERROR: UART receive buffer overflow.");
        if (!recoverReceiver("UART receive buffer overflow")) {
          mode = Mode::SavePending;
        }
        break;
      default:
        break;
    }
  }
}

bool startRecordingReceiver() {
  uart_config_t config = {};
  config.baud_rate = DMX_BAUD;
  config.data_bits = UART_DATA_8_BITS;
  config.parity = UART_PARITY_DISABLE;
  config.stop_bits = UART_STOP_BITS_2;
  config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  config.source_clk = UART_SCLK_DEFAULT;
  esp_err_t err = uart_param_config(DMX_UART, &config);
  if (err == ESP_OK) {
    err = uart_set_pin(DMX_UART, UART_PIN_NO_CHANGE, DMX_RX_PIN,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  }
  bool installed = false;
  if (err == ESP_OK) {
    err = uart_driver_install(DMX_UART, RX_BUFFER_SIZE, 0, RX_EVENT_QUEUE_SIZE,
                              &rxEvents, 0);
    installed = err == ESP_OK;
  }
  if (err == ESP_OK) {
    err = uart_set_rx_timeout(DMX_UART, 1);
  }
  if (err == ESP_OK) {
    err = uart_enable_intr_mask(DMX_UART, UART_FRM_ERR_INT_ENA_M);
  }
  if (err != ESP_OK) {
    Serial.printf("ERROR: Could not start DMX receiver: %s\n", esp_err_to_name(err));
    if (installed) {
      const esp_err_t cleanup = uart_driver_delete(DMX_UART);
      if (cleanup != ESP_OK) {
        Serial.printf("ERROR: Could not remove UART receiver: %s\n", esp_err_to_name(cleanup));
      }
    }
    rxEvents = nullptr;
    return false;
  }
  recordingState.reset();
  rxSynchronized = false;
  rxFrameBytes = 0;
  rxSpanError = false;
  invalidRxSpans = 0;
  lastRxReportMs = millis();
  return true;
}

bool stopRecordingReceiver() {
  if (rxEvents == nullptr) {
    return true;
  }
  const esp_err_t err = uart_driver_delete(DMX_UART);
  if (err != ESP_OK) {
    Serial.printf("ERROR: Could not stop DMX receiver: %s\n", esp_err_to_name(err));
    return false;
  }
  rxEvents = nullptr;
  return true;
}

bool verifyRecording(const char *path, const Sequence &recording) {
  File file = SD.open(path, FILE_READ);
  const size_t size = static_cast<size_t>(recording.frameCount) * DMX_FRAME_SIZE;
  if (!file || file.isDirectory() || file.size() != size) {
    Serial.printf("ERROR: Cannot verify recording %s size.\n", path);
    return false;
  }
  uint8_t buffer[256];
  for (size_t offset = 0; offset < size;) {
    const size_t count = size - offset < sizeof(buffer) ? size - offset : sizeof(buffer);
    if (file.read(buffer, count) != count ||
        memcmp(buffer, recording.data + offset, count) != 0) {
      Serial.printf("ERROR: Recording verification failed for %s at byte %lu.\n",
                    path, static_cast<unsigned long>(offset));
      file.close();
      return false;
    }
    offset += count;
  }
  file.close();
  return true;
}

bool saveRecording(uint8_t index) {
  char path[16], temp[16], backup[16];
  const unsigned button = static_cast<unsigned>(index + 1);
  snprintf(path, sizeof(path), "/b_%03u.bin", button);
  snprintf(temp, sizeof(temp), "/b_%03u.tmp", button);
  snprintf(backup, sizeof(backup), "/b_%03u.bak", button);
  if (SD.exists(temp) || SD.exists(backup)) {
    Serial.printf("ERROR: %s or %s already exists; inspect it before saving.\n", temp, backup);
    return false;
  }
  File file = SD.open(temp, FILE_WRITE);
  if (!file) {
    Serial.printf("ERROR: Cannot create %s.\n", temp);
    return false;
  }
  const Sequence &recording = recordings[index];
  const size_t size = static_cast<size_t>(recording.frameCount) * DMX_FRAME_SIZE;
  bool written = true;
  for (size_t offset = 0; offset < size;) {
    const size_t count = size - offset < 4096 ? size - offset : 4096;
    if (file.write(recording.data + offset, count) != count) {
      Serial.printf("ERROR: Short write of %s at byte %lu.\n",
                    temp, static_cast<unsigned long>(offset));
      written = false;
      break;
    }
    offset += count;
  }
  file.flush();
  file.close();
  if (!written || !verifyRecording(temp, recording)) {
    if (!SD.remove(temp)) {
      Serial.printf("ERROR: Cannot remove incomplete %s; inspect it before retrying.\n", temp);
    }
    return false;
  }
  const bool hadOldFile = SD.exists(path);
  if (hadOldFile && !SD.rename(path, backup)) {
    Serial.printf("ERROR: Cannot back up %s; verified %s retained.\n", path, temp);
    return false;
  }
  if (!SD.rename(temp, path)) {
    Serial.printf("ERROR: Cannot install %s; verified %s retained.\n", path, temp);
    if (hadOldFile && !SD.rename(backup, path)) {
      Serial.printf("ERROR: Cannot restore %s from %s; manual recovery required.\n", path, backup);
    }
    return false;
  }
  if (!verifyRecording(path, recording)) {
    Serial.printf("ERROR: %s did not verify; preserve %s for recovery.\n", path, backup);
    return false;
  }
  if (hadOldFile && !SD.remove(backup)) {
    Serial.printf("ERROR: Saved %s, but could not remove backup %s.\n", path, backup);
  }
  heap_caps_free(sequences[index].data);
  sequences[index] = recording;
  recordings[index] = {};
  Serial.printf("Saved %s: %lu frames.\n", path,
                static_cast<unsigned long>(sequences[index].frameCount));
  return true;
}

bool saveRecordings() {
  bool haveRecordings = false;
  for (const Sequence &recording : recordings) {
    haveRecordings |= recording.data != nullptr;
  }
  if (!haveRecordings) {
    return true;
  }
  bool success = initializeStorage();
  if (success) {
    for (uint8_t i = 0; i < SEQUENCE_COUNT; ++i) {
      if (recordings[i].data != nullptr && !saveRecording(i)) {
        success = false;
        break;
      }
    }
  }
  if (sdSpiStarted) {
    if (!finishStorage()) {
      success = false;
    }
  }
  if (!success) {
    Serial.println("ERROR: Save incomplete. Recordings remain in PSRAM; resolve the error and press # to retry.");
  }
  return success;
}

void trySaveRecordings() {
  if (!stopRecordingReceiver()) {
    Serial.println("ERROR: Receiver remains active; press # to retry.");
    return;
  }
  if (saveRecordings()) {
    playbackReady = false;
    for (const Sequence &sequence : sequences) {
      playbackReady |= sequence.data != nullptr && sequence.frameCount != 0;
    }
    mode = Mode::AwaitPlayback;
    Serial.println("Save complete. Disconnect the external DMX controller, then press # to enable playback.");
  }
}

bool startPlaybackOutput() {
  dmxSerial.begin(DMX_BAUD, SERIAL_8N2, DMX_RX_PIN, DMX_TX_PIN);
  if (!dmxSerial) {
    Serial.println("ERROR: Could not start DMX transmit UART; output remains disabled.");
    return false;
  }
  digitalWrite(DMX_ENABLE_PIN, HIGH);
  if (digitalRead(DMX_ENABLE_PIN) != HIGH) {
    Serial.println("ERROR: DMX enable did not go high; output disabled.");
    digitalWrite(DMX_ENABLE_PIN, LOW);
    dmxSerial.end();
    return false;
  }
  dmxReady = true;
  activeSequence = -1;
  frameIndex = 0;
  nextFrameAtUs = esp_timer_get_time();
  return true;
}

void handleButton(uint8_t button) {
  if (mode == Mode::Recording) {
    if (button == '#') {
      finishCapture(recordingState.activeButton());
      recordingState.abort();
      mode = Mode::SavePending;
      trySaveRecordings();
    }
    return;
  }
  if (mode == Mode::SavePending) {
    if (button == '#') {
      trySaveRecordings();
    }
    return;
  }
  if (mode == Mode::AwaitPlayback) {
    if (button == '#') {
      if (startPlaybackOutput()) {
        mode = Mode::Playback;
        Serial.println("Playback enabled; blackout selected.");
      }
    }
    return;
  }
  if (button == '*') {
    digitalWrite(DMX_ENABLE_PIN, LOW);
    dmxReady = false;
    dmxSerial.end();
    activeSequence = -1;
    frameIndex = 0;
    if (digitalRead(DMX_ENABLE_PIN) != LOW) {
      Serial.println("ERROR: DMX enable is not low; receiver was not started.");
      mode = Mode::AwaitPlayback;
      return;
    }
    if (startRecordingReceiver()) {
      mode = Mode::Recording;
      Serial.println("Recording mode. Change channel 512 to 1-9 to start; press # to save.");
    } else {
      mode = Mode::AwaitPlayback;
      Serial.println("Disconnect the external DMX controller, then press # to resume playback.");
    }
    return;
  }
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
  const esp_err_t enableLevel = gpio_set_level(static_cast<gpio_num_t>(DMX_ENABLE_PIN), 0);
  pinMode(DMX_ENABLE_PIN, OUTPUT);
  digitalWrite(DMX_ENABLE_PIN, LOW);
  const esp_err_t enableInput = gpio_input_enable(static_cast<gpio_num_t>(DMX_ENABLE_PIN));
  Serial.begin(115200);
  delay(100);
  if (enableLevel != ESP_OK || enableInput != ESP_OK ||
      digitalRead(DMX_ENABLE_PIN) != LOW) {
    Serial.printf("ERROR: Could not set DMX direction low (output: %s, input: %s).\n",
                  esp_err_to_name(enableLevel), esp_err_to_name(enableInput));
    return;
  }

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

  if (sdSpiStarted && !finishStorage()) {
    return;
  }
  if (!startPlaybackOutput()) {
    mode = Mode::AwaitPlayback;
    Serial.println("Disconnect the external DMX controller, then press # to retry playback.");
    return;
  }

  if (playbackReady && keypadReady) {
    Serial.println("DMX replay ready.");
  } else {
    Serial.println("DMX transmitting blackout; playback is unavailable.");
  }
}

void loop() {
  if (mode == Mode::Recording) {
    serviceReceiver();
    const uint32_t now = millis();
    if (static_cast<uint32_t>(now - lastRxReportMs) >= 10000) {
      lastRxReportMs = now;
      if (invalidRxSpans != 0) {
        Serial.printf("ERROR: Rejected %lu invalid DMX spans since recording started.\n",
                      static_cast<unsigned long>(invalidRxSpans));
      }
    }
  }
  if (keypadReady) {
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
