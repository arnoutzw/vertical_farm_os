#!/usr/bin/env python3
"""
GrowOS — Raspberry Pi Backend Server
=====================================
Flask + WebSocket server that bridges the PWA dashboard
with ESP32 sensor nodes over serial/WiFi.

Hardware:  Raspberry Pi 4B + ESP32-WROOM-32
Grow:      DWC Hydroponic, 60×60cm tent
Sensors:   DHT22, DS18B20, pH (SEN0161), EC (DFRobot),
           HC-SR04, BH1750, MH-Z19B, Pi Camera

Install:
    pip install flask flask-cors websockets pyserial
    # Optional: pip install picamera2 (for camera support)

Run:
    python3 server.py
"""

import asyncio
import json
import logging
import os
import sqlite3
import time
import threading
from datetime import datetime, timedelta
from pathlib import Path

from flask import Flask, jsonify, request, send_from_directory
from flask_cors import CORS

try:
    import serial
    HAS_SERIAL = True
except ImportError:
    HAS_SERIAL = False
    print("⚠  pyserial not installed — running in simulation mode")

try:
    import websockets
    HAS_WS = True
except ImportError:
    HAS_WS = False
    print("⚠  websockets not installed — WebSocket disabled")

# ═══════════════════════════════════════════
#  Configuration
# ═══════════════════════════════════════════

CONFIG = {
    "HTTP_PORT": 5000,
    "WS_PORT": 8765,
    "ESP32_SERIAL": "/dev/ttyUSB0",         # or /dev/ttyACM0
    "ESP32_BAUD": 115200,
    "SENSOR_INTERVAL": 2,                    # seconds between reads
    "DB_PATH": "growos_data.db",
    "STATIC_DIR": "static",
    "CAMERA_ENABLED": False,                 # Set True if Pi Camera connected
    "TIMELAPSE_DIR": "static/timelapse",
}

# ═══════════════════════════════════════════
#  Logging
# ═══════════════════════════════════════════

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(message)s",
    datefmt="%H:%M:%S"
)
log = logging.getLogger("GrowOS")

# ═══════════════════════════════════════════
#  Database
# ═══════════════════════════════════════════

def init_db():
    """Initialize SQLite database for sensor history."""
    db = sqlite3.connect(CONFIG["DB_PATH"])
    db.execute("""
        CREATE TABLE IF NOT EXISTS sensor_log (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp TEXT NOT NULL,
            air_temp REAL, humidity REAL,
            ph REAL, ec REAL,
            water_temp REAL, water_level REAL,
            ppfd REAL, co2 REAL
        )
    """)
    db.execute("""
        CREATE TABLE IF NOT EXISTS dose_log (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp TEXT NOT NULL,
            action TEXT, volume_ml REAL,
            result TEXT
        )
    """)
    db.execute("""
        CREATE TABLE IF NOT EXISTS alerts (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            timestamp TEXT NOT NULL,
            level TEXT, message TEXT
        )
    """)
    db.commit()
    db.close()
    log.info("Database initialized: %s", CONFIG["DB_PATH"])

def log_sensors(data: dict):
    """Store a sensor reading in the database."""
    db = sqlite3.connect(CONFIG["DB_PATH"])
    db.execute("""
        INSERT INTO sensor_log (timestamp, air_temp, humidity, ph, ec, water_temp, water_level, ppfd, co2)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
    """, (
        datetime.now().isoformat(),
        data.get("airtemp"), data.get("humidity"),
        data.get("ph"), data.get("ec"),
        data.get("watertemp"), data.get("waterlevel"),
        data.get("ppfd"), data.get("co2")
    ))
    db.commit()
    db.close()

def log_dose(action: str, volume: float, result: str = "OK"):
    db = sqlite3.connect(CONFIG["DB_PATH"])
    db.execute(
        "INSERT INTO dose_log (timestamp, action, volume_ml, result) VALUES (?, ?, ?, ?)",
        (datetime.now().isoformat(), action, volume, result)
    )
    db.commit()
    db.close()

def get_sensor_history(hours: int = 24):
    """Retrieve sensor history for the last N hours."""
    db = sqlite3.connect(CONFIG["DB_PATH"])
    db.row_factory = sqlite3.Row
    cutoff = (datetime.now() - timedelta(hours=hours)).isoformat()
    rows = db.execute(
        "SELECT * FROM sensor_log WHERE timestamp > ? ORDER BY timestamp",
        (cutoff,)
    ).fetchall()
    db.close()
    return [dict(r) for r in rows]

# ═══════════════════════════════════════════
#  ESP32 Serial Communication
# ═══════════════════════════════════════════

class ESP32Bridge:
    """Manages serial communication with ESP32."""

    def __init__(self):
        self.serial = None
        self.latest_data = {
            "airtemp": 24.3, "humidity": 62, "ph": 5.8, "ec": 1.4,
            "watertemp": 20.1, "waterlevel": 78, "ppfd": 620, "co2": 850
        }
        self.controls = {
            "lights": True, "fan": True, "airpump": True, "co2": False,
            "autodose": True, "topoff": True, "circ": True
        }
        self.connected = False

    def connect(self):
        """Open serial connection to ESP32."""
        if not HAS_SERIAL:
            log.warning("Serial not available — using simulation")
            return False
        try:
            self.serial = serial.Serial(
                CONFIG["ESP32_SERIAL"],
                CONFIG["ESP32_BAUD"],
                timeout=2
            )
            self.connected = True
            log.info("ESP32 connected on %s", CONFIG["ESP32_SERIAL"])
            return True
        except Exception as e:
            log.error("ESP32 connection failed: %s", e)
            self.connected = False
            return False

    def read_sensors(self) -> dict:
        """Read latest sensor data from ESP32."""
        if self.serial and self.serial.is_open:
            try:
                self.serial.write(b"READ_SENSORS\n")
                line = self.serial.readline().decode().strip()
                if line:
                    data = json.loads(line)
                    self.latest_data.update(data)
            except Exception as e:
                log.warning("Serial read error: %s", e)
        else:
            # Simulation: slight jitter
            import random
            for key, val in self.latest_data.items():
                if isinstance(val, (int, float)):
                    jitter = (random.random() - 0.5) * 0.4
                    self.latest_data[key] = round(val + jitter, 1)
                    if key in ("humidity", "waterlevel", "ppfd", "co2"):
                        self.latest_data[key] = int(self.latest_data[key])

        return self.latest_data.copy()

    def send_command(self, command: str, payload: dict = None):
        """Send a control command to ESP32."""
        msg = json.dumps({"cmd": command, **(payload or {})})
        if self.serial and self.serial.is_open:
            try:
                self.serial.write((msg + "\n").encode())
                log.info("Sent to ESP32: %s", msg)
            except Exception as e:
                log.error("Serial write error: %s", e)
        else:
            log.info("Command (sim): %s", msg)

esp = ESP32Bridge()

# ═══════════════════════════════════════════
#  Flask HTTP Server
# ═══════════════════════════════════════════

app = Flask(__name__, static_folder=CONFIG["STATIC_DIR"])
CORS(app)

@app.route("/")
def serve_index():
    return send_from_directory(CONFIG["STATIC_DIR"], "index.html")

@app.route("/<path:path>")
def serve_static(path):
    return send_from_directory(CONFIG["STATIC_DIR"], path)

# ── API: Sensors ──

@app.route("/api/sensors", methods=["GET"])
def api_sensors():
    """Return latest sensor readings."""
    return jsonify(esp.latest_data)

@app.route("/api/sensors/history", methods=["GET"])
def api_sensor_history():
    """Return sensor history. Query param: hours (default 24)."""
    hours = request.args.get("hours", 24, type=int)
    return jsonify(get_sensor_history(hours))

# ── API: Controls ──

@app.route("/api/toggle", methods=["POST"])
def api_toggle():
    """Toggle a device on/off."""
    data = request.json
    device = data.get("device")
    state_val = data.get("state")
    if device:
        esp.controls[device] = state_val
        esp.send_command("toggle", {"device": device, "state": state_val})
        log.info("Toggle %s → %s", device, state_val)
    return jsonify({"ok": True, "controls": esp.controls})

@app.route("/api/climate_setpoints", methods=["POST"])
def api_climate_setpoints():
    """Update climate control setpoints."""
    data = request.json
    esp.send_command("climate_setpoints", data)
    log.info("Climate setpoints: %s", data)
    return jsonify({"ok": True})

# ── API: Dosing ──

@app.route("/api/dose", methods=["POST"])
def api_dose():
    """Trigger a manual dose."""
    data = request.json
    dose_type = data.get("type", "unknown")
    volume = data.get("volume_ml", 2)
    esp.send_command("dose", {"type": dose_type, "volume_ml": volume})
    log_dose(dose_type, volume)
    log.info("Dose: %s → %.1f ml", dose_type, volume)
    return jsonify({"ok": True})

# ── API: Schedule ──

@app.route("/api/schedule", methods=["POST"])
def api_schedule():
    """Update light schedule."""
    data = request.json
    esp.send_command("schedule", data)
    log.info("Schedule updated: %s", data)
    return jsonify({"ok": True})

# ── API: Camera ──

@app.route("/api/snapshot", methods=["POST"])
def api_snapshot():
    """Capture a camera snapshot."""
    if CONFIG["CAMERA_ENABLED"]:
        try:
            from picamera2 import Picamera2
            cam = Picamera2()
            ts = datetime.now().strftime("%Y%m%d_%H%M%S")
            path = f"{CONFIG['TIMELAPSE_DIR']}/snap_{ts}.jpg"
            os.makedirs(CONFIG["TIMELAPSE_DIR"], exist_ok=True)
            cam.start_and_capture_file(path)
            cam.close()
            log.info("Snapshot saved: %s", path)
            return jsonify({"ok": True, "path": path})
        except Exception as e:
            return jsonify({"ok": False, "error": str(e)}), 500
    return jsonify({"ok": False, "error": "Camera not enabled"})

@app.route("/api/stream")
def api_stream():
    """MJPEG camera stream endpoint (requires picamera2)."""
    if not CONFIG["CAMERA_ENABLED"]:
        return "Camera not enabled", 503

    from picamera2 import Picamera2
    import io

    def generate():
        cam = Picamera2()
        cam.configure(cam.create_video_configuration(main={"size": (1280, 720)}))
        cam.start()
        try:
            while True:
                buf = io.BytesIO()
                cam.capture_file(buf, format="jpeg")
                frame = buf.getvalue()
                yield (b"--frame\r\n"
                       b"Content-Type: image/jpeg\r\n\r\n" + frame + b"\r\n")
                time.sleep(0.1)
        finally:
            cam.close()

    from flask import Response
    return Response(generate(), mimetype="multipart/x-mixed-replace; boundary=frame")

# ── API: System ──

@app.route("/api/esp_restart", methods=["POST"])
def api_esp_restart():
    esp.send_command("restart")
    return jsonify({"ok": True})

@app.route("/api/export_csv", methods=["POST"])
def api_export_csv():
    """Export sensor history as CSV."""
    import csv
    import io
    rows = get_sensor_history(hours=168)  # 7 days
    output = io.StringIO()
    if rows:
        writer = csv.DictWriter(output, fieldnames=rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)
    from flask import Response
    return Response(
        output.getvalue(),
        mimetype="text/csv",
        headers={"Content-Disposition": "attachment; filename=growos_export.csv"}
    )

# ═══════════════════════════════════════════
#  WebSocket Server
# ═══════════════════════════════════════════

ws_clients = set()

async def ws_handler(websocket, path):
    """Handle a WebSocket client connection."""
    ws_clients.add(websocket)
    log.info("WS client connected (%d total)", len(ws_clients))
    try:
        async for message in websocket:
            try:
                data = json.loads(message)
                cmd = data.pop("command", None)
                if cmd:
                    esp.send_command(cmd, data)
                    log.info("WS command: %s %s", cmd, data)
            except json.JSONDecodeError:
                pass
    except websockets.ConnectionClosed:
        pass
    finally:
        ws_clients.discard(websocket)
        log.info("WS client disconnected (%d remaining)", len(ws_clients))

async def broadcast_sensors():
    """Periodically read sensors and broadcast to all WS clients."""
    while True:
        data = esp.read_sensors()
        log_sensors(data)
        message = json.dumps({"type": "sensors", "payload": data})
        if ws_clients:
            await asyncio.gather(
                *[client.send(message) for client in ws_clients.copy()],
                return_exceptions=True
            )
        await asyncio.sleep(CONFIG["SENSOR_INTERVAL"])

async def start_ws_server():
    """Start the WebSocket server."""
    if not HAS_WS:
        log.warning("WebSocket server disabled (install websockets)")
        return

    server = await websockets.serve(ws_handler, "0.0.0.0", CONFIG["WS_PORT"])
    log.info("WebSocket server running on ws://0.0.0.0:%d", CONFIG["WS_PORT"])
    await asyncio.gather(
        server.wait_closed(),
        broadcast_sensors()
    )

# ═══════════════════════════════════════════
#  Main Entry Point
# ═══════════════════════════════════════════

def run_flask():
    """Run Flask in a thread."""
    app.run(host="0.0.0.0", port=CONFIG["HTTP_PORT"], debug=False)

def main():
    print(r"""
     ___                  ___  ___
    / __|_ _ _____ __ __ / _ \/ __|
   | (_ | '_/ _ \ V  V /| (_) \__ \
    \___|_| \___/\_/\_/  \___/|___/

    DWC Vertical Farm Controller v1.0.0
    Raspberry Pi + ESP32 Platform
    """)

    # Initialize
    init_db()
    os.makedirs(CONFIG["TIMELAPSE_DIR"], exist_ok=True)

    # Connect ESP32
    esp.connect()

    # Start Flask in background thread
    flask_thread = threading.Thread(target=run_flask, daemon=True)
    flask_thread.start()
    log.info("HTTP server running on http://0.0.0.0:%d", CONFIG["HTTP_PORT"])

    # Start WebSocket server (main thread event loop)
    try:
        asyncio.run(start_ws_server())
    except KeyboardInterrupt:
        log.info("Shutting down GrowOS...")

if __name__ == "__main__":
    main()
