"""读取 GrowBuddy 书桌终端串口日志，用于上板验收。

用法：python serial_log.py COM3 20
"""
import sys
import time

import serial


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "COM3"
    seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 15.0
    ser = serial.Serial(port, 115200, timeout=0.2)
    try:
        # 先复位到运行模式，再持续读取。USB-Serial/JTAG 用 DTR/RTS 组合复位。
        ser.setDTR(False)
        ser.setRTS(True)
        time.sleep(0.15)
        ser.setRTS(False)
        time.sleep(0.15)
        deadline = time.time() + seconds
        buf = bytearray()
        while time.time() < deadline:
            chunk = ser.read(4096)
            if chunk:
                buf.extend(chunk)
        sys.stdout.buffer.write(buf)
        sys.stdout.buffer.flush()
    finally:
        ser.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())