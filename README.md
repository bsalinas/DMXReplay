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
| DMX RS485 enable / onboard SD MISO | 9 |
| DMX TX | 11 |
| DMX RX | 12 |
| Onboard SD MOSI | 8 |
| Onboard SD SCK | 10 |
| Onboard SD CS | 25 |

The firmware enables the RS485 transmitter with GPIO9 high.

### Onboard SD and GPIO9
Note that the RS485 enable and the SD Card CS use the same pin (GPIO9). Because of
this the SD card is only read at the start. This can briefly enable the DMX transmitter
which can cause strange behavior on your DMX devices.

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
remains in blackout. DMX output is disabled if the I2C bus cannot start or
the SPI bus cannot be started to release SD MISO.

Example test sequences are provided in
[`examples/dmx-test-sequences/`](examples/dmx-test-sequences/). Each file has
31 frames: its numbered channel rises from 0 to 30 while all other channels
remain at 0. Copy the desired `.bin` files to the card's root directory.

## Capturing Sequences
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
