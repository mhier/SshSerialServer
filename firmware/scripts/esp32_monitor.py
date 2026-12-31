#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""Serial monitor and reset control for the ESP32 programming port (J1).

J1 wires DTR -> IO0 and RTS -> EN directly (see README "Programming / reset
interface"), so the host drives the reset line and the boot-mode strap over the
same FTDI port that carries the console. Opening the port can transiently
assert DTR/RTS and leave the chip held in reset or dropped into download mode,
so a clean reset pulse on startup restores a known-good state.

Usage:
    esp32_monitor.py <port> [--baud 115200]

Interactive keys:
    r  reset (normal boot)
    b  reset into download/bootloader mode
    q  quit
"""

import argparse
import select
import sys
import termios
import time
import tty

import serial

BAUD_DEFAULT = 115200


def reset_pulse(port, io0_high=True):
    """Pulse EN low to reset; IO0 selects the boot mode during the pulse."""
    port.dtr = not io0_high
    time.sleep(0.05)
    port.rts = True
    time.sleep(0.1)
    port.rts = False


def run(port, baud):
    ser = serial.Serial(port, baudrate=baud, timeout=0)
    ser.dtr = False  # IO0 high -> normal boot mode
    ser.rts = False  # EN high  -> running
    reset_pulse(ser)  # start from a known-good state

    fd = sys.stdin.fileno()
    old = termios.tcgetattr(fd)
    tty.setcbreak(fd)
    print("monitor running: r=reset  b=bootloader  q=quit")

    try:
        while True:
            ready, _, _ = select.select([ser, sys.stdin], [], [], 0.1)
            if ser in ready:
                data = ser.read(4096)
                if data:
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
            if sys.stdin in ready:
                ch = sys.stdin.read(1)
                if ch == "r":
                    reset_pulse(ser, io0_high=True)
                    print("\n[reset]")
                elif ch == "b":
                    reset_pulse(ser, io0_high=False)
                    print("\n[bootloader]")
                elif ch == "q":
                    break
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, old)
        ser.rts = False  # never leave the board held in reset
        ser.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("port", help="serial device, e.g. /dev/ttyUSB0")
    parser.add_argument("--baud", type=int, default=BAUD_DEFAULT,
                        help="console baud rate (default %(default)s)")
    args = parser.parse_args()

    try:
        run(args.port, args.baud)
    except serial.SerialException as exc:
        sys.exit(f"error: {exc}")


if __name__ == "__main__":
    main()
