# Relatório — Biblioteca de Mídia Tipada em `device.media` (`0.6.1-stage6`)

- **Data:** 28/12/2026
- **Commit base:** `8669c25` (`feat(stage5-6): fecha Fire TV app.open estado-primeiro, Chromecast Cast v2, Xbox wake local e relatorios`)
- **Versão do firmware:** `0.6.1-stage6` (Protocolo v1)
- **ESP-IDF fixado:** `v5.5.7` (Espressif EIM CLI)
- **Hardware testado:** ESP32-S3 N16R8 (`COM6`, rev `v0.2`, 16 MB Flash QIO, 8 MB Octal PSRAM, identidade de hardware `vesta-443ae8`)
- **Regras preservadas:** nenhuma credencial, IP, MAC ou SSID em log nem neste relatório; sem URL livre vinda de fora, sem endereço arbitrário, sem shell livre e sem interpolação; nenhum proxy genérico; nenhum eFuse ativado; lista fechada de comandos intacta além desta evolução do `device.media`; deduplicação persistente mantida; Echo Dot fechado sem tentativa; validade curta (`expires_at <= now + 300` s) e confirmação de vínculo honesta após `SUBACK` preservadas sem regressão.

---

## 1. O que foi feito

Foi implementado o contrato da biblioteca de mídia tipada sobre o comando fechado `device.media` para o Chromecast (`Sala de estar`), mantendo o modelo de segurança sem URL livre:

1. **Suporte a item tipado resolvido pelo gateway (`params.item`) em `main/vesta_cmd.c` e `main/vesta_cast.h`:**
   - `device.media` com `action: "play"` passou a aceitar o objeto tipado `params.item` resolvido pelo gateway a partir do cadastro do dono, mantendo retrocompatibilidade com `params.media` e `action: "stop"`.
   - Qualquer campo desconhecido (como `url`, `uri`, `href`, `src` ou `cmd`), `source_kind` diferente de `"catalog"`, `catalog_id` fora da tabela fixa na flash ou divergência entre `media_type`/`mime_type` e o item da tabela é recusado imediatamente com `status: "rejected"`.
   - `params.media` e `params.item` são mutuamente exclusivos; em `action: "stop"`, ambos são recusados.
   - O título vindo do cadastro do dono (`item.title`) é sanitizado em `vesta_cast_sanitize_title()` (ASCII imprimível seguro, sem aspas, barras, tags HTML ou `://`) antes de ir como metadado visual no Chromecast.

2. **Construção estruturada do `LOAD` via `cJSON` (zero interpolação) e motivos fechados de falha (`main/vesta_cast.c`):**
   - Substituída a montagem via `snprintf` do payload `LOAD` do Google Cast v2 por `cJSON_CreateObject()` + `cJSON_PrintUnformatted()`, eliminando qualquer interpolação de string.
   - Mantida integralmente a rotina **estado primeiro** (`GET_STATUS` no `receiver-0` antes de agir), confirmação real de `play` somente mediante `MEDIA_STATUS` com `playerState == "PLAYING"` e confirmação real de `stop` mediante `RECEIVER_STATUS`.
   - Motivos de falha na carga agora são estritamente diferenciados e fechados (`media_load_failed` com `status: "failed"` quando o Chromecast responde `LOAD_FAILED` ou `INVALID_REQUEST`, `receiver_launch_failed`, `playback_not_confirmed`, `stop_not_confirmed`, `chromecast_unreachable`, `execution_timeout`).
   - Execução mantida 100% no worker existente (`vesta_cmd_wk`, pilha de `10240` bytes), fora do handler MQTT, com teto `VESTA_CAST_MAX_BUDGET_MS = 11000 ms` sempre abaixo de `timeout_ms`.

---

## 2. Arquivos alterados

- `main/vesta_cast.h` — tipos fechados `vesta_cast_media_type_t`, `vesta_cast_stream_type_t`, `vesta_cast_resolved_item_t`, novos códigos `VESTA_CAST_RES_RECEIVER_FAILED` e `VESTA_CAST_RES_LOAD_FAILED`, e helpers de catálogo e sanitização.
- `main/vesta_cast.c` — metadados de tipo no catálogo fixo `.rodata`, `vesta_cast_sanitize_title()`, montagem do `LOAD` 100% via `cJSON` e diferenciação de `LOAD_FAILED` / `INVALID_REQUEST` e falha de `LAUNCH`.
- `main/vesta_cmd.c` — validação estrita de `params.item` (schema fechado, coerência de `media_type`/`mime_type`, rejeição de URL livre), inclusão de `item_id`/`media_type`/`stream_type` na resposta e mapeamento dos motivos fechados de falha.
- `main/vesta_version.h` e `CMakeLists.txt` — versão atualizada para `0.6.1-stage6`.
- `relatorios/antigravity/biblioteca-midia-2026-12-28.md` *(novo)* — este relatório.

---

## 3. Contrato literal novo para o gateway (`device.media`)

- **Comando:** `"device.media"`
- **Target aceito** *(case-insensitive)*: `"chromecast"`, `"sala-de-estar"`, `"sala de estar"`, `"chromecast-sala"`, `"living-room"` *(Echo Dot retorna `unverified` / `closed_for_local_command` sem tentativa de rede; outros alvos retornam `rejected` / `unsupported_target_in_stage6`)*.
- **Campos de `params`:**
  - `"action"` *(obrigatório)*: `"play"` *(ou `"tocar"`)* | `"stop"` *(ou `"parar"`)*
  - Em `"action": "play"`, aceita **um** dos modos abaixo (mutuamente exclusivos; se ambos omitidos, usa `demo-audio` padrão):
    1. **Modo biblioteca tipada (`"item"`):** objeto JSON fechado com as chaves:
       - `"item_id"` *(obrigatório)*: string `1..64` chars `[A-Za-z0-9._:-]` (ID do item no cadastro do dono)
       - `"title"` *(obrigatório)*: string `1..64` chars (título sanitizado exibido na TV)
       - `"media_type"` *(obrigatório)*: `"audio"` | `"video"`
       - `"source_kind"` *(obrigatório)*: `"catalog"` *(única fonte aceita sem URL livre)*
       - `"catalog_id"` *(obrigatório)*: `"demo-audio"` | `"demo-short"` | `"demo-video"`
       - `"mime_type"` *(opcional)*: quando informado, deve coincidir com o `catalog_id` (`"audio/mpeg"` para `demo-audio`; `"video/mp4"` para `demo-short` e `demo-video`)
       - `"stream_type"` *(opcional)*: `"buffered"` *(padrão)* | `"live"`
       - **Proibido:** qualquer outra chave (incluindo `url`, `uri`, `href`, `src`, `cmd`) gera `status: "rejected"` / `reason: "unexpected_params"`.
    2. **Modo atalho legado (`"media"`):** `"demo-audio"` | `"demo-short"` | `"demo-video"` (e aliases).

### Motivos fechados de rejeição e falha

| `status` | `reason` | Significado |
|---|---|---|
| `rejected` | `unexpected_params` | Chave fora do contrato (inclui qualquer tentativa de URL/URI livre ou conflito `media`+`item`) |
| `rejected` | `missing_action_param` | Campo `params.action` ausente |
| `rejected` | `unsupported_action` | `action` diferente de `play`/`stop` |
| `rejected` | `invalid_media_item` | `params.item` ausente de campo obrigatório, tipo inválido ou `stream_type` inválido |
| `rejected` | `unsupported_source_kind` | `item.source_kind` diferente de `"catalog"` |
| `rejected` | `unsupported_catalog_id` | `item.catalog_id` fora da tabela fixa na flash |
| `rejected` | `media_type_mismatch` | `item.media_type` ou `item.mime_type` incompatível com o `catalog_id` |
| `failed` | `chromecast_unreachable` | Chromecast não localizado na LAN ou porta `8009` inacessível |
| `failed` | `media_load_failed` | Chromecast retornou `LOAD_FAILED` ou `INVALID_REQUEST` ao carregar a mídia |
| `failed` | `chromecast_error` | Erro de transporte/TLS na sessão local Cast v2 |
| `unverified` | `receiver_launch_failed` | Default Media Receiver (`CC1AD845`) não retornou `transportId` |
| `unverified` | `playback_not_confirmed` | `LOAD` enviado mas Chromecast não confirmou `playerState == "PLAYING"` |
| `unverified` | `stop_not_confirmed` | `STOP` enviado mas `RECEIVER_STATUS` não confirmou encerramento |
| `timeout` | `execution_timeout` | Operação excedeu o `timeout_ms` do envelope |

### Exemplos literais de envelopes válidos

**Tocar item tipado resolvido da biblioteca do dono:**
```json
{
  "version": 1,
  "command_id": "cmd-media-lib-01",
  "vesta_id": "vesta-443ae8",
  "command": "device.media",
  "target": "sala-de-estar",
  "timeout_ms": 15000,
  "expires_at": 1798480000,
  "params": {
    "action": "play",
    "item": {
      "item_id": "bib-som-sala-01",
      "title": "Som Relaxante da Sala",
      "media_type": "audio",
      "source_kind": "catalog",
      "catalog_id": "demo-audio",
      "mime_type": "audio/mpeg",
      "stream_type": "buffered"
    }
  }
}
```

**Parar reprodução:**
```json
{
  "version": 1,
  "command_id": "cmd-media-stop-01",
  "vesta_id": "vesta-443ae8",
  "command": "device.media",
  "target": "sala-de-estar",
  "timeout_ms": 15000,
  "expires_at": 1798480000,
  "params": {
    "action": "stop"
  }
}
```

---

## 4. Testes na placa real (`COM6`) e resultados honestos

Compilação limpa com ESP-IDF `v5.5.7` sem avisos nem erros (`vesta_firmware.bin` = `0x124ce0` bytes, 71% livres na `ota_0`), gravação via `idf.py -p COM6 flash` preservando NVS e chave ADB, e verificação de boot na serial `COM6`:

| Verificação realizada na placa real | Evidência capturada na serial (`COM6`) | Resultado |
|---|---|---|
| **Compilação limpa `0.6.1-stage6`** | `vesta_firmware.bin`: `0x124ce0` bytes (71% livres em `ota_0`), zero warnings. | **PASS** |
| **Gravação preservando NVS, deduplicação e chave ADB** | `App version: 0.6.1-stage6`, `Dedup store restored from storage: 40/64 entries (0 interrupted in-flight)`, `Loaded persisted ADB RSA-2048 key from storage`, `Command worker initialized (queue_depth=8, stack=10240)`. | **PASS** |
| **Conexão Wi-Fi, SNTP, TLS e `SUBACK` honesto** | `SNTP clock synchronized: 2026-12-28T17:26:45Z` → `Certificate validated` → `SUBACK accepted for vesta/vesta-443ae8/cmd (msg_id=38288, granted_qos=1)` (LED azul fixo, unidade online). | **PASS** |
| **Disparo ponta a ponta de `params.item` via gateway no Chromecast** | Ainda não disparado pelo gateway/dono nesta rodada (o transporte Cast v2 `demo-audio` + `stop` já havia sido validado na placa real em 27/12/2026). Registrado com honestidade como pendente de exercício ponta a ponta assim que o gateway adotar `params.item`. | **PENDENTE (teste gateway)** |

---

## 5. Riscos

- **Catálogo fechado na flash (`demo-audio`, `demo-short`, `demo-video`):** para impedir URLs livres vindas de fora, todo `params.item` exige `source_kind: "catalog"` mapeado para um `catalog_id` pré-gravado na flash; adicionar novas faixas/streams exigirá atualização de firmware (ou futura fatia específica de servidor local autenticado, se aprovada).
- **Falha conhecida de `demo-video` no Chromecast da casa:** conforme registrado em 27/12/2026, o item `demo-video` retornou `LOAD_FAILED` no Chromecast local (agora reportado com `status: "failed"`, `reason: "media_load_failed"`), enquanto `demo-audio` confirmou `PLAYING` em `2,62 s` e passou a ser o padrão quando omitido.

---

## 6. O que ficou fora do escopo

- Aceitação de URLs livres, endereços arbitrários ou streams de terceiros enviados no envelope MQTT.
- Integração com Amazon, Google Home, YouTube ou Spotify (Frente 3).
- Controle de volume, pausa ou seek no Chromecast.
- Proxy genérico, novos comandos fora da lista fechada ou ativação de eFuses.
- Criação de tag ou release no GitHub.
