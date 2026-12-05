
import socket
import struct
import time

ARTNET_PORT = 6454
ARTDMX_OPCODE = 0x5000
TARGET_UNIVERSE = 0

# DMX channel 512 is byte index 511
MARKER_INDEX = 511
DMX_CHANNELS = 512

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
sock.bind(("0.0.0.0", ARTNET_PORT))

print(f"Listening for Art-Net on UDP port {ARTNET_PORT}...")
print(f"Recording universe {TARGET_UNIVERSE}")

current_file = None
current_button = 0
frame_count = 0
start_time = None


def finish_recording():
    global current_file, current_button, frame_count, start_time

    if current_file is not None:
        current_file.close()

        duration = time.monotonic() - start_time

        print(
            f"Finished b_{current_button:03d}.bin: "
            f"{frame_count} frames, "
            f"{duration:.2f} seconds"
        )

        current_file = None
        current_button = 0
        frame_count = 0
        start_time = None


def start_recording(button):
    global current_file, current_button, frame_count, start_time

    filename = f"b_{button:03d}.bin"

    current_file = open(filename, "wb")
    current_button = button
    frame_count = 0
    start_time = time.monotonic()

    print(f"Recording started: {filename}")


while True:
    packet, addr = sock.recvfrom(2048)

    # Check Art-Net header
    if len(packet) < 18 or packet[:8] != b"Art-Net\x00":
        continue

    opcode = struct.unpack_from("<H", packet, 8)[0]

    if opcode != ARTDMX_OPCODE:
        continue

    # Read ArtDMX packet fields
    universe = struct.unpack_from("<H", packet, 14)[0]
    length = struct.unpack_from(">H", packet, 16)[0]

    if universe != TARGET_UNIVERSE:
        continue

    # Need all 512 channels to read the marker
    if length < DMX_CHANNELS:
        continue

    # DMX start code
    start_code = 0

    # Extract DMX channel data
    channels = bytearray(packet[18:18 + length])

    if len(channels) < DMX_CHANNELS:
        continue

    # Read channel 512
    button = channels[MARKER_INDEX]

    # Marker changed
    if button != current_button:
        finish_recording()

        if button != 0:
            start_recording(button)

    # Write frame while recording
    if current_file is not None:

        # Clear channel 512 so it doesn't affect the lights
        channels[MARKER_INDEX] = 0

        # Write start code followed by all 512 channels
        current_file.write(bytes([start_code]) + channels[:DMX_CHANNELS])

        frame_count += 1

        if frame_count % 100 == 0:
            current_file.flush()