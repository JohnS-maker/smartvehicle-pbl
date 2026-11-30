# SmartVehicle — Protótipo v0.5 (dashboard + carro)

```text
Dashboard (browser) ──HTTP──► server/server.py ──Wi-Fi HTTP──► ESP32 (firmware v0.5)
                                   │            └─ou USB série─┘      │
                                   └─► data/telemetry.csv             └─ HC-SR04 bloqueia o avanço localmente
```

## 1. Firmware (Arduino IDE)

1. Abrir `firmware/SmartVehicle_Firmware_v05/SmartVehicle_Firmware_v05.ino`.
2. Placa: **ESP32 Dev Module**. Carregar.
3. Monitor série a 115200: deve aparecer `Access Point: SmartVehicle-G2` e `IP: 192.168.4.1`.

Por omissão o ESP32 cria a sua própria rede (**SmartVehicle-G2**, password `smartvehicle`), para não
depender da rede da universidade (o eduroam não funciona com o ESP32 desta forma). Para usar outra rede:
`WIFI_MODO_AP = false` e preencher `STA_SSID`/`STA_PASSWORD` (o IP aparece no monitor série).

Teste rápido sem dashboard, com o PC ligado à rede SmartVehicle-G2:
- `http://192.168.4.1/api/status`
- `http://192.168.4.1/api/control?throttle=1&steering=0` (avança 0,4 s)

Os comandos de série da v0.4 continuam a funcionar (F/R/E/D/P), além de `?` (estado em JSON).

## 2. Servidor + dashboard

Ligar o portátil à rede **SmartVehicle-G2** e correr (Python 3, sem dependências):

```bash
python3 server/server.py --esp32 http://192.168.4.1
```

Abrir **http://localhost:8000/?mode=esp32**: o dashboard entra logo em modo ESP32.
Conduzir com WASD ou com os botões (o carro só se move enquanto a tecla estiver premida).

Outros modos:

| Comando | Para quê |
|---|---|
| `python3 server/server.py --sim` | Testar sem carro (simulador com o mesmo comportamento) |
| `python3 server/server.py --serial COM5` | Plano B por cabo USB (`pip install pyserial`). No Windows, correr com o Python do Windows (o WSL não vê portas COM sem `usbipd`) |
| abrir `dashboard/index.html?mode=esp32&api=http://192.168.4.1` | Plano C: dashboard fala diretamente com o ESP32, sem servidor |

## 3. API

| Método | Caminho | Corpo / resposta |
|---|---|---|
| GET | `/api/status` | `{"movement","distance_cm","speed_kmh","obstacle","blocked","sensor_ok","brake","pwm",...}` |
| POST | `/api/control` | `{"throttle":-1\|0\|1,"steering":-1\|0\|1}` (409 se recusado pelo bloqueio frontal) |

## 4. Segurança (no ESP32, independente do Wi-Fi)

- Avanço (e curvas, que avançam uma roda) bloqueado a ≤ 20 cm; libertado a ≥ 25 cm.
- Sem leitura válida do HC-SR04, o avanço fica bloqueado. O dashboard mostra "BLOQUEADO".
- Cada comando expira em 400 ms: perda de Wi-Fi, servidor em baixo ou separador sem foco param o carro.

## 5. Ainda por fazer

- Encoders LM393: código pronto, mas desligado (`ENCODERS_ATIVOS = false`). Ligar aos pinos 34/35,
  confirmar `FUROS_DISCO` e `DIAMETRO_RODA_CM`, e calibrar. Até lá a velocidade aparece "Indisponível".
- MySQL: a telemetria vai para `data/telemetry.csv`, que serve de base para a tabela.
- Faróis, piscas e buzina (botões já existem no dashboard, desativados).
