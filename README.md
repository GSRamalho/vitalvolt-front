# VitalVolt

Monitoramento de uma caixa térmica com ESP32: temperatura, umidade, acelerômetro, GPS, bateria e acesso por cartão RFID. O ESP32 envia as leituras para esta API, que grava tudo num banco SQLite, gera os alertas e serve o painel web com mapa real (Leaflet + OpenStreetMap).

## Requisitos

- Node.js 22.13 ou mais novo (usa o SQLite que já vem no Node, sem compilar nada)

## Como rodar

```bash
npm install
cp .env.example .env      # no Windows: copy .env.example .env
npm run seed              # cria data/vitalvolt.db com 7 dias de dados do mockup
npm start                 # abre em http://localhost:3000
```

Em outro terminal, para simular o ESP32 enviando dados ao vivo:

```bash
npm run simulate
```

O simulador continua a viagem do mockup pelo trajeto em Curitiba e aceita estas teclas:

| Tecla | O que faz |
|---|---|
| `c` | aproxima um cartão cadastrado (destrava, abre e fecha a tampa) |
| `d` | aproxima um cartão desconhecido (acesso negado) |
| `v` | abre a tampa sem cartão (alerta de violação) |
| `i` / `b` / `t` | impacto / movimento brusco / inclinação |
| `h` | liga ou desliga um aquecimento (temperatura sai da faixa) |
| `p` | pausa o envio (o painel marca "sem conexão" após 12 s) |
| `x` | sai |

Opções: `npm run simulate -- --interval 2 --progress 0 --loop --url http://localhost:3000`

### Contas do mockup

| Perfil | E-mail | Senha |
|---|---|---|
| Admin | admin@vitalvolt.com | admin123 |
| Usuário | beatriz@vitalvolt.com | user123 |
| Usuário | guilherme@vitalvolt.com | user123 |
| Usuário | mariaclara@vitalvolt.com | user123 |
| Usuário | emanuelle@vitalvolt.com | user123 |

Com `DEMO_LOGIN=true` a tela de login mostra o "Acesso rápido" com essas contas. Desative em produção.

## Estrutura

```
src/
  server.js          servidor Express e monitor de conexão
  db.js              banco SQLite e criação das tabelas
  engine.js          regras: grava leituras, gera alertas, RFID, tampa, conexão
  auth.js            senhas (scrypt), tokens de login (JWT) e chave do ESP32
  routes/            device.js (ESP32), dashboard.js (painel), admin.js, auth.js
scripts/
  seed.js            recria o banco com o mockup
  simulate.js        ESP32 simulado
  mock-data.js       trajeto, usuários e modelos de sensor do mockup
public/              painel web (HTML, CSS e JS sem build)
firmware/            exemplo de sketch para o ESP32 (Arduino IDE)
data/                arquivo do banco (criado pelo seed ou pelo servidor)
```

## API do ESP32

Todas as rotas exigem o cabeçalho `X-Device-Key` com o valor de `DEVICE_KEY` do `.env`.

### `POST /api/device/telemetry`

Enviar a cada 5 s. Todos os campos são opcionais; mande o que o hardware tiver.

```json
{
  "ts": 1793743200000,
  "temp": 4.6, "hum": 61.2,
  "lat": -25.4497, "lng": -49.2881, "speed": 34, "sats": 9, "hdop": 0.9, "alt": 934,
  "ax": 0.03, "ay": -0.02, "az": 0.99, "accPeak": 1.12, "tilt": 3,
  "battV": 3.92, "currentMa": 124, "charging": false,
  "lidOpen": false, "locked": true, "rssi": -71,
  "firmware": "1.4.2", "network": "LTE-M"
}
```

- `ts`: horário da leitura em milissegundos (NTP ou GPS). Sem ele, o servidor usa o próprio horário.
- `accPeak`: maior aceleração (em g) medida desde o último envio. Sem ele, o servidor calcula a partir de `ax`, `ay`, `az`.
- Resposta: `{ "ok": true, "ts": ..., "configVersion": ... }`. Quando `configVersion` mudar, chame `GET /api/device/config`.

### `POST /api/device/telemetry/batch`

Leituras guardadas enquanto o ESP32 estava sem conexão: `{ "readings": [ { "ts": ..., ... }, ... ] }` (até 2000 por vez, cada uma com `ts`).

### `POST /api/device/rfid`

`{ "uid": "E2:5B:90:14" }` → `{ "allowed": true, "name": "Guilherme", "unlockMs": 5000 }` ou `{ "allowed": false, "reason": "Cartão não cadastrado" }`. O ESP32 só destrava se `allowed` for `true`.

### `POST /api/device/lid`

`{ "state": "open" }` ou `{ "state": "closed" }` quando o sensor da tampa mudar. Uma abertura sem cartão autorizado no último minuto gera o alerta "Tampa aberta sem cartão autorizado".

### `GET /api/device/config`

Faixa segura, limites do acelerômetro, intervalo de envio e a lista de cartões autorizados (para o ESP32 decidir o acesso mesmo sem internet).

Teste rápido com curl:

```bash
curl -X POST http://localhost:3000/api/device/telemetry \
  -H "Content-Type: application/json" -H "X-Device-Key: vv07-chave-de-teste" \
  -d '{"temp":4.8,"hum":60,"lat":-25.44,"lng":-49.28,"accPeak":1.05,"battV":3.9}'
```

## Regras de alerta

| Alerta | Quando |
|---|---|
| Temperatura fora da faixa | leitura fora da faixa segura; fecha quando volta, com pico e duração |
| Impacto / movimento brusco | `accPeak` ≥ 2,5 g / ≥ 1,5 g |
| Inclinação excessiva | `tilt` acima de 45° |
| Sem conexão com o ESP32 | 12 s sem leituras; fecha na próxima leitura com o tempo sem dados |
| Acesso negado | cartão não cadastrado ou descadastrado |
| Tampa aberta sem cartão | sensor da tampa abriu sem RFID autorizado |
| Bateria baixa | abaixo de 20% sem carregar |
| Chegou ao destino | entrou na cerca virtual do destino da viagem |

Os limites ficam na tabela `settings`. A faixa segura é editada pelo admin no painel.

## API do painel

Login em `POST /api/auth/login` (`{ email, password }`) devolve um token; as demais rotas usam `Authorization: Bearer <token>`.

| Rota | Quem | O que devolve |
|---|---|---|
| `GET /api/status` | todos | última leitura, conexão, viagem, contagens |
| `GET /api/readings?range=6h\|24h\|7d` | todos | séries agregadas para os gráficos |
| `GET /api/track` | todos | trajeto da viagem atual |
| `GET /api/alerts?days=7` | todos | alertas |
| `GET /api/access?days=7&result=&q=` | todos | histórico de acessos |
| `GET/POST /api/users`, `DELETE /api/users/:id` | admin | usuários e cartões |
| `GET /api/cards/unknown` | admin | cartões recusados que ainda não pertencem a ninguém |
| `PUT /api/settings/range` | admin | altera a faixa segura (`{ min, max }`) |
| `GET /api/settings/history`, `/api/settings/preview` | admin | histórico e prévia da faixa |

## Firmware de exemplo

`firmware/vitalvolt_esp32/vitalvolt_esp32.ino` lê SHT31, MPU-6050, NEO-6M, RC522, reed switch e tensão da bateria, envia a telemetria, consulta o servidor a cada cartão e guarda até 15 min de leituras quando fica sem conexão. Ajuste Wi-Fi, `SERVER` (IP do computador com o servidor) e `DEVICE_KEY` no topo do arquivo. Para testar na rede local, o computador e o ESP32 precisam estar na mesma rede.

## Antes de colocar em produção

- Defina `JWT_SECRET` e `DEVICE_KEY` longos e aleatórios, e `DEMO_LOGIN=false`.
- Sirva por HTTPS (atrás de um proxy como Caddy ou Nginx, ou numa plataforma como Render ou Railway) e use HTTPS também no ESP32.
- Troque os blocos do OpenStreetMap por um provedor com chave se o uso for intenso.
- A cada 5 s são ~17 mil leituras por dia; considere apagar ou agregar leituras antigas.
