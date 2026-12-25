import argparse
import asyncio
import json
import os
import random
import sys
import time
from typing import Dict, Optional, Set

import serial
import serial.tools.list_ports
import websockets

WS_HOST = "localhost"
WS_PORT = 8765
BAUD_RATE = 115200
BASE_DIR = os.path.dirname(os.path.abspath(__file__))
STATE_FILE = os.path.join(BASE_DIR, "cordon_state.json")

FLAG_SEISMIC = 1 << 0  # 1 (PIR AM312)
FLAG_RADAR   = 1 << 1  # 2 (RCWL-0516)
FLAG_METAL   = 1 << 2  # 4 (QMC5883L)
FLAG_TAMPER  = 1 << 3  # 8 (Enclosure tamper)
FLAG_VEHICLE = 1 << 4  # 16 (Heavy ferromagnetic vehicle)

MSG_HEARTBEAT = 1
MSG_ALARM     = 2
MSG_TAMPER    = 3

DEFAULT_MOCK_NODES = {
    "1": {"name": "SENSOR-01", "coords": [50.45025, 30.52315], "radius": 7},
    "2": {"name": "SENSOR-02", "coords": [50.45010, 30.52340], "radius": 7},
    "3": {"name": "SENSOR-03", "coords": [50.44995, 30.52365], "radius": 7},
}

connected_clients: Set = set()
is_mock_mode: bool = False
mock_seq: int = 0


def load_saved_nodes() -> Optional[Dict]:
    if is_mock_mode:
        return json.loads(json.dumps(DEFAULT_MOCK_NODES))

    if os.path.exists(STATE_FILE):
        try:
            with open(STATE_FILE, "r", encoding="utf-8") as f:
                data = json.load(f)
                if isinstance(data, dict) and isinstance(data.get("nodes"), dict):
                    return data["nodes"]
        except Exception as e:
            print(f"[STATE] Failed to read {STATE_FILE}: {e}")
    return None


def save_nodes_to_disk(nodes: Dict):
    if is_mock_mode:
        print(f"[STATE] Mock mode active: skipping overwrite of {os.path.basename(STATE_FILE)}")
        return

    tmp_path = STATE_FILE + ".tmp"
    try:
        with open(tmp_path, "w", encoding="utf-8") as f:
            json.dump({"nodes": nodes}, f, indent=2, ensure_ascii=False)
        os.replace(tmp_path, STATE_FILE)
        print(f"[STATE] Saved {len(nodes)} sensor node(s) to cordon_state.json")
    except Exception as e:
        print(f"[STATE] Failed to write {STATE_FILE}: {e}")
        try:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)
        except OSError:
            pass


async def broadcast(packet_dict: Dict, exclude_ws=None):
    payload = json.dumps(packet_dict)
    print(f"[TX -> WS] {payload}")
    targets = [ws for ws in list(connected_clients) if ws is not exclude_ws]
    if not targets:
        return

    results = await asyncio.gather(*(ws.send(payload) for ws in targets), return_exceptions=True)
    for ws, res in zip(targets, results):
        if isinstance(res, Exception):
            connected_clients.discard(ws)


async def ws_handler(websocket, *_):
    connected_clients.add(websocket)
    client_addr = websocket.remote_address
    print(f"[WS] Operator dashboard connected: {client_addr} (total: {len(connected_clients)})")

    saved_nodes = load_saved_nodes()
    if saved_nodes is not None:
        try:
            await websocket.send(json.dumps({"cmd": "load_state", "nodes": saved_nodes}))
        except Exception:
            pass

    try:
        async for message in websocket:
            try:
                data = json.loads(message)
            except (json.JSONDecodeError, TypeError):
                continue

            if not isinstance(data, dict):
                continue

            cmd = data.get("cmd")
            if cmd == "save_state" and isinstance(data.get("nodes"), dict):
                save_nodes_to_disk(data["nodes"])
                await broadcast({"cmd": "load_state", "nodes": data["nodes"]}, exclude_ws=websocket)
            else:
                print(f"[WS] Ignored unsupported client message from {client_addr}")
    except websockets.exceptions.ConnectionClosed:
        pass
    except Exception as e:
        print(f"[WS] Client handler error ({client_addr}): {e}")
    finally:
        connected_clients.discard(websocket)
        print(f"[WS] Operator dashboard disconnected: {client_addr}")


def find_gateway_port() -> Optional[str]:
    ports = serial.tools.list_ports.comports()
    espressif_ports = []
    usb_uart_ports = []
    uart_keywords = ("ESP32", "USB JTAG", "CP210", "CH340", "CH9102", "FTDI", "USB-SERIAL")
    ignore_keywords = ("BLUETOOTH", "BTHENUM", "MODEM", "COMMUNICATIONS PORT (COM1)")

    for p in ports:
        desc = f"{p.description or ''} {p.manufacturer or ''} {p.hwid or ''}".upper()
        if any(bad in desc for bad in ignore_keywords):
            continue
        if p.vid == 0x303A:  # Espressif native USB-Serial/JTAG (ESP32-C3)
            espressif_ports.append(p)
        elif any(k in desc for k in uart_keywords):
            usb_uart_ports.append(p)

    candidates = espressif_ports if espressif_ports else usb_uart_ports
    if not candidates:
        return None

    if len(candidates) > 1:
        port_list = ", ".join(f"{c.device} ({c.description})" for c in candidates)
        print(f"[SERIAL] Multiple USB devices detected: {port_list}")
        print(f"[SERIAL] Auto-selecting {candidates[0].device}. Use --port COMx to select Gateway explicitly.")
    return candidates[0].device


def _open_serial_port(port_name: str) -> serial.Serial:
    ser = serial.Serial()
    ser.port = port_name
    ser.baudrate = BAUD_RATE
    ser.timeout = 0.05
    # Configure DTR/RTS inactive BEFORE open() so ESP32-C3 USB-Serial/JTAG does not reset on connect
    ser.dtr = False
    ser.rts = False
    ser.open()
    return ser


def _read_serial_chunk(ser: serial.Serial) -> bytes:
    waiting = ser.in_waiting
    return ser.read(waiting if waiting > 0 else 1)


async def serial_reader_task(explicit_port: Optional[str]):
    print("[SERIAL] Starting hardware gateway listener...")
    while True:
        port_name = explicit_port or find_gateway_port()
        if not port_name:
            print("[SERIAL] Waiting for ESP32-C3 Gateway USB connection...")
            await asyncio.sleep(2.0)
            continue

        ser = None
        rx_buffer = ""
        try:
            ser = await asyncio.to_thread(_open_serial_port, port_name)
            print(f"[SERIAL] Connected to Gateway on {port_name} @ {BAUD_RATE} baud")
            while True:
                chunk = await asyncio.to_thread(_read_serial_chunk, ser)
                if not chunk:
                    await asyncio.sleep(0.01)
                    continue

                rx_buffer += chunk.decode("utf-8", errors="ignore")
                # Protect against unbounded buffer if peer streams garbage without newline
                if len(rx_buffer) > 8192:
                    rx_buffer = rx_buffer[-4096:]

                while "\n" in rx_buffer:
                    raw_line, rx_buffer = rx_buffer.split("\n", 1)
                    raw_line = raw_line.strip()
                    if not raw_line:
                        continue

                    if raw_line.startswith("{") and raw_line.endswith("}"):
                        try:
                            packet = json.loads(raw_line)
                            if isinstance(packet, dict):
                                await broadcast(packet)
                        except json.JSONDecodeError:
                            print(f"[SERIAL] Malformed JSON ignored: {raw_line}")
                    else:
                        print(f"[GATEWAY LOG] {raw_line}")
        except (serial.SerialException, OSError) as e:
            print(f"[SERIAL] Connection lost on {port_name} ({e}). Reconnecting in 2s...")
            await asyncio.sleep(2.0)
        finally:
            if ser is not None:
                try:
                    ser.close()
                except Exception:
                    pass


def build_packet(node_id: int, msg_type: int, flags: int, hops: int = 0) -> Dict:
    global mock_seq
    mock_seq += 1
    return {
        "id": node_id,
        "type": msg_type,
        "flags": flags,
        "radar": 1 if (flags & FLAG_RADAR) else 0,
        "metal": 1 if (flags & FLAG_METAL) else 0,
        "bat": 3.95,
        "hops": hops,
        "rssi": round(random.uniform(-84.0, -56.0), 1),
        "seq": mock_seq,
        "epoch": 1,
        "ch": random.randint(0, 3),
        "auth": "CCM",
    }


def read_keypress_nonblocking() -> Optional[str]:
    if sys.platform == "win32":
        import msvcrt
        if msvcrt.kbhit():
            ch = msvcrt.getwch()
            # Extended keys (arrows, F-keys) emit two-char sequences starting with \x00 or \xe0
            if ch in ("\x00", "\xe0"):
                if msvcrt.kbhit():
                    msvcrt.getwch()
                return None
            return ch.lower()
    return None


def print_mock_controls():
    print("\n" + "=" * 72)
    print("  CORDON TACTICAL SIMULATOR (--mock mode)")
    print("=" * 72)
    print("  Interactive Hotkeys (Windows terminal):")
    print("    [1] [2] [3] -> RED ALARM: Armed Intruder (PIR+RADAR+METAL) Node 1/2/3")
    print("    [4] [5] [6] -> ORANGE ALARM: Bio-Target (PIR+RADAR) Node 1/2/3")
    print("    [7] [8] [9] -> YELLOW WARNING: Thermal Contact (PIR only) Node 1/2/3")
    print("    [V]         -> RED ALARM: Vehicle (PIR+RADAR+HEAVY METAL) on Node 2")
    print("    [M]         -> RED ALARM: Ferromagnetic Contact (PIR+METAL) on Node 1")
    print("    [H]         -> Send HEARTBEAT (Battery OK) for Nodes 1, 2, 3")
    print("    [T]         -> Send TAMPER / Enclosure Breach alarm")
    print("    [A]         -> Toggle Auto-Patrol Scenario ON / OFF")
    print("    [Q]         -> Quit simulator")
    print("=" * 72 + "\n")


async def mock_simulator_task():
    print_mock_controls()
    auto_mode = True
    last_auto_time = time.monotonic()
    auto_step = 0

    scenario_steps = [
        (1, MSG_HEARTBEAT, 0, 0),
        (2, MSG_HEARTBEAT, 0, 1),
        (3, MSG_HEARTBEAT, 0, 1),
        (1, MSG_ALARM, FLAG_SEISMIC, 0),
        (1, MSG_ALARM, FLAG_SEISMIC | FLAG_RADAR, 0),
        (2, MSG_ALARM, FLAG_SEISMIC | FLAG_RADAR | FLAG_METAL, 1),
        (3, MSG_ALARM, FLAG_SEISMIC | FLAG_RADAR | FLAG_METAL | FLAG_VEHICLE, 1),
    ]

    while True:
        key = read_keypress_nonblocking()
        if key:
            if key in ("1", "2", "3"):
                nid = int(key)
                flags = FLAG_SEISMIC | FLAG_RADAR | FLAG_METAL
                hops = 1 if nid > 1 else 0
                await broadcast(build_packet(nid, MSG_ALARM, flags, hops))
            elif key in ("4", "5", "6"):
                nid = int(key) - 3
                flags = FLAG_SEISMIC | FLAG_RADAR
                hops = 1 if nid > 1 else 0
                await broadcast(build_packet(nid, MSG_ALARM, flags, hops))
            elif key in ("7", "8", "9"):
                nid = int(key) - 6
                flags = FLAG_SEISMIC
                hops = 1 if nid > 1 else 0
                await broadcast(build_packet(nid, MSG_ALARM, flags, hops))
            elif key == "v":
                flags = FLAG_SEISMIC | FLAG_RADAR | FLAG_METAL | FLAG_VEHICLE
                await broadcast(build_packet(2, MSG_ALARM, flags, 1))
            elif key == "m":
                flags = FLAG_SEISMIC | FLAG_METAL
                await broadcast(build_packet(1, MSG_ALARM, flags, 0))
            elif key == "h":
                for nid in (1, 2, 3):
                    await broadcast(build_packet(nid, MSG_HEARTBEAT, 0, 1 if nid > 1 else 0))
                    await asyncio.sleep(0.15)
            elif key == "t":
                await broadcast(build_packet(2, MSG_TAMPER, FLAG_TAMPER, 1))
            elif key == "a":
                auto_mode = not auto_mode
                state_str = "ENABLED" if auto_mode else "PAUSED (Manual keys only)"
                print(f"[MOCK] Auto-Patrol Scenario: {state_str}")
                last_auto_time = time.monotonic()
            elif key == "q":
                print("[MOCK] Exiting...")
                return

        now = time.monotonic()
        if auto_mode and (now - last_auto_time >= 5.0):
            last_auto_time = now
            nid, mtype, flags, hops = scenario_steps[auto_step % len(scenario_steps)]
            auto_step += 1
            await broadcast(build_packet(nid, mtype, flags, hops))

        await asyncio.sleep(0.05)


async def main():
    global is_mock_mode
    parser = argparse.ArgumentParser(description="CORDON Serial-to-WebSocket Bridge")
    parser.add_argument("--mock", action="store_true", help="Run tactical simulator without hardware")
    parser.add_argument("--port", type=str, default=None, help="Explicit COM port (e.g. COM3)")
    args = parser.parse_args()

    is_mock_mode = args.mock
    print(f"[BRIDGE] Starting WebSocket Server on ws://{WS_HOST}:{WS_PORT}")
    async with websockets.serve(ws_handler, WS_HOST, WS_PORT):
        if args.mock:
            await mock_simulator_task()
        else:
            await serial_reader_task(args.port)


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\n[BRIDGE] Stopped by operator.")
