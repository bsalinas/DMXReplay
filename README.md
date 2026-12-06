# DMX Replay

This device replays DMX512 frame sequences from a microSD card. Press a
Qwiic Keypad button 1-9 to play its sequence repeatedly at 30 frames per
second. Press the same button again to stop, or press 0 to select blackout.
In the stopped/blackout state the device continues transmitting zero-valued
DMX frames.

The goal of the project is to allow you to record a sequence from some computer
software onto an SD card and then play it back without needing the computer.

## Hardware

- [SparkFun Thing Plus ESP32-C5](https://www.sparkfun.com/sparkfun-thing-plus-esp32-c5.html)
- [SparkFun ESP32 DMX to LED Shield](https://www.sparkfun.com/sparkfun-esp32-thing-plus-dmx-to-led-shield.html), used for its DMX connectors and isolation only
- [SparkFun Qwiic Keypad](https://www.sparkfun.com/sparkfun-qwiic-keypad-12-button.html)
- A microSD card in the C5's onboard slot


Connections used by the firmware:

| Signal | ESP32-C5 GPIO |
| --- | ---: |
| Qwiic SDA | 23 |
| Qwiic SCL | 24 |
| DMX RS485 enable (jumper to shield 485/EN) | 1 (A0) |
| DMX TX | 11 |
| DMX RX | 12 |
| Onboard SD MISO | 9 |
| Onboard SD MOSI | 8 |
| Onboard SD SCK | 10 |
| Onboard SD CS | 25 |

Connect C5 **A0/GPIO1** to the C5 **FREEBIE** contact, which aligns with
shield **485/EN** (shield connector pin 16). Verify the contacts before
connecting power. FREEBIE does not connect to a C5 GPIO on its own; without
the jumper the shield's direction input can float and interfere with DMX.
GPIO1 low selects receive and high enables the transmitter. GPIO9 remains
dedicated to onboard SD MISO.

Disconnect DMX during power-up, reset, and uploads: pin states during boot
are not controlled by the sketch. Never connect an external DMX transmitter
while the player is transmitting. Do not bridge the shield's isolated and
non-isolated grounds.

## Frame files

Place any of these files in the onboard card's root directory:

```text
b_001.bin
b_002.bin
b_003.bin
b_004.bin
b_005.bin
b_006.bin
b_007.bin
b_008.bin
b_009.bin
```

Each file is a concatenation of raw 513-byte frames, with no header or
separator. Each frame contains a zero start code followed by the 512 DMX
channel values. The file size must be a nonzero multiple of 513 bytes.
Playback wraps to the first frame after the last one. Data is run at 30Hz.

At startup the firmware independently loads each available valid file into
PSRAM and reports failures on the serial monitor. Each file retains its
numbered button; pressing a button whose file was not loaded leaves the
current playback or blackout unchanged. If no sequences load, playback
remains in blackout. A keypad is required to select playback or enter recording.

Example test sequences are provided in
[`examples/dmx-test-sequences/`](examples/dmx-test-sequences/). Each file has
31 frames: its numbered channel rises from 0 to 30 while all other channels
remain at 0. Copy the desired `.bin` files to the card's root directory.

### Inspecting sequence files

Use the Python standard-library decoder to print one CSV row per frame:

```powershell
python decode_sequence.py b_001.bin --channels 1-4,512
python decode_sequence.py b_001.bin --channels 1-4 --start-frame 1 --end-frame 20
python decode_sequence.py b_001.bin --channels 1-4 --changes-only
python decode_sequence.py b_001.bin > b_001.csv
```

By default all 512 channels are included. Channel and frame numbers start at
1; the start code is shown separately. Values are decimal (0-255). Frame
ranges are inclusive. `--changes-only` prints the first selected frame and any
subsequent frame where a selected channel changes, so an intermediate return
to a previous color remains visible. Without it, every selected frame is
printed. Playback loops from the last frame to the first, so inspect both
ends when investigating flicker. The decoder rejects empty or truncated
files and nonzero start codes, matching the player. Output redirection should
use a different file from the input.

## Recording from DMX

The player can record full-universe physical DMX frames at the assumed
playback rate of 30 Hz; incoming timing is not saved. Connect the GPIO1
jumper described above and monitor the USB serial output at 115200 baud.
The receive path has been tested with one 514-byte BREAK-to-BREAK pattern;
its leading-extra-byte interpretation remains hardware-dependent.

1. Disconnect the external DMX controller before powering or resetting the
   player. Press `*` to enter recording mode and wait for the serial message
   confirming that the receiver is ready. DMX transmission is disabled.
2. Connect the controller. Send full 512-channel frames with a zero start code.
   The first valid frame establishes the channel 512 baseline; change its
   value to 1-9 to start recording the corresponding button. A change to
   another 1-9 finishes the previous capture and starts the next with the
   transition frame. Any other value finishes the active capture without
   starting another. The recorded frame includes channel 512 unchanged.
3. Press `#` to finish an active recording and save completed captures to SD.
   Only complete received spans are included. The newest completed recording
   for each button replaces its earlier recording. If no capture was made,
   existing files remain unchanged.
4. After the serial message says saving is complete, **disconnect the external
   DMX controller**, then press `#` again to enable playback. Playback resumes
   in blackout; select a button to play a sequence.

Captures are buffered in PSRAM until saved. If PSRAM is exhausted or a UART
error, queue saturation, or invalid frame is detected during capture, the
current recording is discarded; prior completed captures and existing files
are retained. The channel must change again before another capture starts.
UART events are not guaranteed to identify the exact physical frame, and the
driver cannot guarantee detection of all event loss, so inspect the output
and validate recordings before use. The recorder currently accepts only
514-byte spans containing two leading zeros, strips the first byte, and saves
the remaining 513 bytes. Other lengths and start codes are rejected.

Saving uses `b_001.tmp` through `b_009.tmp` as temporary files and `.bak` as
backups. Each temporary file is read back and checked before replacing its
corresponding `.bin`. Save failures are reported; unsaved recordings remain
in PSRAM and `#` retries the save. Existing `.tmp` or `.bak` files block
replacement to avoid overwriting possible recovery data. Inspect and recover
them before retrying; losing power also loses recordings still in PSRAM.
After a power interruption, check for `.tmp` and `.bak` files on the card
before recording again. Back up important sequences separately; SD writes
are not guaranteed atomic across power loss.

## Capturing Sequences from Art-Net
The `capture_from_artnet.py` script listens for DMX data via Artnet on your local computer.
You can connect [QLC+](https://qlcplus.org/) to gather DMX commands for a show you created

### Assigning Button Numbers
We are using DMX channel 512 to indicate whether a sequence should be saved.
If the value is on channel 512 is 1-9 then it will save that sequence to the corresponding file.
It will start the file when it sees the first value and then stop it when channel 512
changes to a different value (a different button or 0 for no button).

### QLC+ Configuration
The QXF Fixture file included here brings in this button number functionality. To use this
python script, set an ARTNET output to your universe with address 127.0.0.1.
Then, under the configuration for the Artnet connection, set the `Transmission Mode` to `Full`.
This will cause it to transmit all of the frames and not just the frames that change.

### Usage
Play back your sequence (I use the Show Manager to combine the different effects I want
with the `Sequence Selector Fixture`) while running the Python script.

The Python script will create files b_001.bin, b_002.bin, etc for each of the sequences it sees.
Copy these to the SD card, insert the SD card into the Arduino and restart the Arduino.
Now your sequences should run when you press the corresponding button. 