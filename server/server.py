#!/usr/bin/env python3
"""SmartVehicle — servidor do protótipo.

Serve o dashboard (pasta ../dashboard) e disponibiliza a API REST que ele usa:

    GET  /api/status    estado atual do veículo (JSON)
    POST /api/control   {"throttle": -1|0|1, "steering": -1|0|1}

O servidor fica entre o dashboard e o ESP32 e pode falar com o carro de três
maneiras:

    --esp32 http://192.168.4.1   Wi-Fi: reencaminha os pedidos para a API do ESP32
    --serial COM5 | /dev/ttyUSB0 USB: envia F/R/E/D/P e lê o estado com '?'
                                 (precisa de: pip install pyserial)
    --sim                        sem carro: simulador, para testar o sistema

Cada estado recebido é guardado em data/telemetry.csv (base para a futura
base de dados MySQL e para a componente de IA).

Só usa a biblioteca padrão do Python (exceto pyserial no modo série).
"""
import argparse
import csv
import json
import os
import threading
import time
import urllib.error
import urllib.request
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.abspath(__file__))
DASHBOARD = os.path.join(ROOT, '..', 'dashboard')
DATA_DIR = os.path.join(ROOT, '..', 'data')

CSV_FIELDS = ['timestamp', 'source', 'movement', 'distance_cm', 'speed_kmh',
              'obstacle', 'blocked', 'pwm', 'throttle', 'steering']


def clamp(v):
    try:
        return max(-1, min(1, int(v)))
    except (TypeError, ValueError):
        return 0


class TelemetryLog:
    """Regista o estado do veículo em CSV, no máximo uma linha a cada 200 ms."""

    def __init__(self, enabled):
        self.enabled = enabled
        self.lock = threading.Lock()
        self.last = 0.0
        self.path = os.path.join(DATA_DIR, 'telemetry.csv')
        if enabled:
            os.makedirs(DATA_DIR, exist_ok=True)
            if not os.path.exists(self.path):
                with open(self.path, 'w', newline='') as f:
                    csv.writer(f).writerow(CSV_FIELDS)

    def write(self, status, source, command):
        if not self.enabled:
            return
        now = time.time()
        with self.lock:
            if now - self.last < 0.2:
                return
            self.last = now
            row = dict(status, timestamp=f'{now:.3f}', source=source,
                       throttle=command['throttle'], steering=command['steering'])
            with open(self.path, 'a', newline='') as f:
                csv.DictWriter(f, CSV_FIELDS, extrasaction='ignore').writerow(row)


# ------------------------------------------------------------------ ligações ao carro

class Esp32Http:
    """Wi-Fi: o ESP32 tem a sua própria API REST; reencaminhamos os pedidos."""
    name = 'wifi'

    def __init__(self, base):
        self.base = base.rstrip('/')

    def _request(self, path, body=None):
        req = urllib.request.Request(self.base + path, data=body, method='POST' if body else 'GET',
                                     headers={'Content-Type': 'application/json'})
        with urllib.request.urlopen(req, timeout=0.6) as r:
            return json.loads(r.read().decode())

    def status(self):
        return self._request('/api/status')

    def control(self, throttle, steering):
        try:
            self._request('/api/control', json.dumps({'throttle': throttle, 'steering': steering}).encode())
        except urllib.error.HTTPError as e:
            if e.code != 409:   # 409 = movimento recusado pelo bloqueio frontal (normal)
                raise


class Esp32Serial:
    """USB: usa os comandos de série do firmware (F/R/E/D/P e '?')."""
    name = 'serial'

    def __init__(self, port):
        try:
            import serial  # pyserial
        except ImportError:
            raise SystemExit('Modo série precisa do pyserial:  pip install pyserial')
        self.port = serial.Serial(port, 115200, timeout=0.1)
        time.sleep(2)   # o ESP32 reinicia ao abrir a porta
        self.lock = threading.Lock()
        self.latest = None
        self.latest_at = 0.0
        threading.Thread(target=self._reader, daemon=True).start()
        threading.Thread(target=self._asker, daemon=True).start()

    def _write(self, data):
        with self.lock:
            self.port.write(data)

    def _asker(self):
        while True:
            self._write(b'?')
            time.sleep(0.2)

    def _reader(self):
        while True:
            line = self.port.readline().decode(errors='replace').strip()
            if not line:
                continue
            if line.startswith('STATUS '):
                try:
                    self.latest = json.loads(line[7:])
                    self.latest_at = time.time()
                except ValueError:
                    pass
            else:
                print('[ESP32]', line)

    def status(self):
        if self.latest is None or time.time() - self.latest_at > 1.0:
            raise ConnectionError('Sem estado recente do ESP32 pela porta série')
        return self.latest

    def control(self, throttle, steering):
        if throttle == 0 and steering == 0:
            cmd = b'P'
        elif throttle < 0:
            cmd = b'R'
        elif steering < 0:
            cmd = b'E'
        elif steering > 0:
            cmd = b'D'
        else:
            cmd = b'F'
        self._write(cmd)


class Simulator:
    """Sem hardware: imita o firmware (bloqueio a 20 cm, comandos expiram)."""
    name = 'sim'

    def __init__(self):
        self.cmd = (0, 0)
        self.cmd_at = 0.0
        self.distance = 120.0
        self.blocked = False

    def _tick(self):
        throttle, steering = self.cmd
        if time.time() - self.cmd_at > 0.4:
            throttle, steering = 0, 0
        if throttle > 0 and steering == 0 and not self.blocked:
            self.distance = max(8.0, self.distance - 1.5)
        elif throttle < 0:
            self.distance = min(150.0, self.distance + 1.5)
        if self.distance <= 20:
            self.blocked = True
        elif self.distance >= 25:
            self.blocked = False
        if self.blocked and throttle >= 0 and (throttle or steering):
            throttle, steering = 0, 0
        return throttle, steering

    def status(self):
        t, s = self._tick()
        moving = bool(t or s)
        names = {(1, 0): 'forward', (-1, 0): 'reverse', (0, -1): 'left', (0, 1): 'right',
                 (1, -1): 'left', (1, 1): 'right', (-1, -1): 'reverse-left', (-1, 1): 'reverse-right'}
        return {'movement': names.get((t, s), 'stopped'), 'distance_cm': round(self.distance, 1),
                'speed_kmh': 1.4 if t else (0.9 if s else 0.0), 'obstacle': self.distance < 40,
                'blocked': self.blocked, 'sensor_ok': True, 'brake': not moving,
                'lights': False, 'left': False, 'right': False, 'pwm': 110 if moving else 0}

    def control(self, throttle, steering):
        self.cmd = (throttle, steering)
        self.cmd_at = time.time()


# ------------------------------------------------------------------ servidor HTTP

def make_handler(link, log):
    last_cmd = {'throttle': 0, 'steering': 0}

    class Handler(SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=DASHBOARD, **kw)

        def log_message(self, fmt, *args):
            if not self.path.startswith('/api/'):   # não encher o terminal com polling
                super().log_message(fmt, *args)

        def _json(self, code, payload):
            body = json.dumps(payload).encode()
            self.send_response(code)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path.split('?')[0] == '/api/status':
                try:
                    status = link.status()
                except Exception as e:  # carro inacessível: o dashboard mostra "offline"
                    return self._json(503, {'error': str(e)})
                status['source'] = link.name
                log.write(status, link.name, last_cmd)
                return self._json(200, status)
            return super().do_GET()

        def do_POST(self):
            if self.path.split('?')[0] != '/api/control':
                return self._json(404, {'error': 'not found'})
            try:
                length = int(self.headers.get('Content-Length') or 0)
                data = json.loads(self.rfile.read(length) or b'{}')
            except ValueError:
                return self._json(400, {'error': 'JSON inválido'})
            throttle, steering = clamp(data.get('throttle')), clamp(data.get('steering'))
            last_cmd.update(throttle=throttle, steering=steering)
            try:
                link.control(throttle, steering)
            except Exception as e:
                return self._json(503, {'error': str(e)})
            return self._json(200, {'ok': True})

    return Handler


def main():
    p = argparse.ArgumentParser(description='Servidor do dashboard SmartVehicle')
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument('--esp32', metavar='URL', help='API do ESP32 por Wi-Fi, ex.: http://192.168.4.1')
    g.add_argument('--serial', metavar='PORTA', help='porta série do ESP32, ex.: COM5 ou /dev/ttyUSB0')
    g.add_argument('--sim', action='store_true', help='simulador (sem hardware)')
    p.add_argument('--port', type=int, default=8000, help='porta do dashboard (8000)')
    p.add_argument('--no-log', action='store_true', help='não gravar data/telemetry.csv')
    args = p.parse_args()

    link = Esp32Http(args.esp32) if args.esp32 else Esp32Serial(args.serial) if args.serial else Simulator()
    log = TelemetryLog(not args.no_log)
    httpd = ThreadingHTTPServer(('0.0.0.0', args.port), make_handler(link, log))
    print(f'SmartVehicle · ligação: {link.name}')
    print(f'Dashboard:  http://localhost:{args.port}/?mode=esp32')
    if log.enabled:
        print(f'Telemetria: {os.path.normpath(log.path)}')
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print('\nA terminar.')


if __name__ == '__main__':
    main()
