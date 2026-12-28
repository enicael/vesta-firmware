# Relatório — Correção da Biblioteca de Mídia: Suporte a `owner_library` com Endereço HTTPS Público Seguro (`0.6.2-stage6`)

- **Data:** 28/12/2026
- **Commit base:** `3d8cd96` (`feat(media): suporta item tipado da biblioteca em device.media sem URL livre, com motivos fechados e relatorio`)
- **Versão do firmware:** `0.6.2-stage6` (Protocolo v1)
- **ESP-IDF fixado:** `v5.5.7` (Espressif EIM CLI)
- **Hardware testado:** ESP32-S3 N16R8 (`COM6`, rev `v0.2`, 16 MB Flash QIO, 8 MB Octal PSRAM, identidade de hardware `vesta-443ae8`)
- **Regras preservadas:** nenhuma credencial, IP, MAC ou SSID em log nem neste relatório; nenhum endereço da casa nem endereço de conteúdo cadastrado vaza em resposta, log ou relatório; nenhum proxy genérico, nenhum shell livre, nenhuma interpolação; lista fechada de comandos intacta além desta evolução do `device.media`; nenhum eFuse ativado; validade curta (`expires_at <= now + 300` s); confirmação de vínculo honesta após `SUBACK`; Echo Dot fechado sem tentativa; deduplicação persistente mantida.

---

## 1. O que foi feito

A versão `0.6.1-stage6` aceitava apenas `source_kind: "catalog"` (os 3 itens fixos de demonstração), impedindo a reprodução de vídeos e músicas cadastrados pelo próprio dono no portal. Na `0.6.2-stage6`, o comando fechado `device.media play` foi evoluído para aceitar itens resolvidos pelo gateway a partir do cadastro do dono (`source_kind: "owner_library"`) com endereço HTTPS público estritamente validado:

1. **Novo `source_kind: "owner_library"` com validação rígida de segurança (`main/vesta_cast.h`, `main/vesta_cast.c`, `main/vesta_cmd.c`):**
   - Aceita `params.item` com `source_kind: "owner_library"`, `media_url` (HTTPS público) e `mime_type` em allowlist fechada coerente com `media_type` (`audio/*` ou `video/*` / HLS / DASH).
   - **Travas obrigatórias implementadas em `vesta_cast_validate_public_https_url()` e `verify_url_dns_is_public()`:**
     - **Esquema obrigatório `https://`:** rejeita `http://`, `ftp://`, `rtsp://`, `file://`, etc. (`insecure_media_url_scheme`).
     - **Proibição de credencial embutida:** rejeita qualquer `@` na autoridade da URL (`media_url_embedded_credentials`).
     - **Bloqueio de hosts locais/privados/reservados:** rejeita `localhost`, hosts sem ponto, TLDs locais (`.local`, `.lan`, `.home`, `.home.arpa`, `.arpa`, `.internal`, `.localdomain`, `.corp`), literais IPv6, notação octal/numérica de IP e todas as faixas IPv4 privadas, loopback, link-local, CGNAT, multicast e reservadas (`private_or_local_media_host`).
     - **Portas restritas:** aceita apenas porta padrão `443` (ou omitida) e `8443`.
     - **Defesa contra DNS Rebinding:** antes de abrir conexão com o Chromecast, o worker resolve o hostname via DNS e valida que todos os endereços IPv4 retornados são públicos; se qualquer IP resolvido cair em faixa privada/reservada, bloqueia com `status: "rejected"` / `reason: "private_or_local_media_host"`.
   - **Privacidade do conteúdo:** `media_url` nunca é gravado em log, nunca é devolvido na resposta MQTT e é zerado da RAM (`mbedtls_platform_zeroize()`) logo após o envio do `LOAD` ao Chromecast e no encerramento do job.
   - **Zero interpolação:** o JSON `LOAD` continua construído 100% via `cJSON` com título sanitizado (`vesta_cast_sanitize_title`).
   - **Retrocompatibilidade preservada:** `params.media` (`demo-audio`, `demo-short`, `demo-video`), `params.item` com `source_kind: "catalog"` e `action: "stop"` permanecem funcionando sem alteração.
   - **Estado primeiro e confirmação honesta:** consulta `RECEIVER_STATUS` antes de executar; `play` só retorna `success` com `playerState == "PLAYING"`; `stop` só retorna `success` com confirmação do `RECEIVER_STATUS`.

---

## 2. Arquivos alterados

- `main/vesta_cast.h` — adição de `vesta_cast_source_kind_t` (`catalog` / `owner_library`), `vesta_cast_url_err_t`, `VESTA_CAST_RES_PRIVATE_HOST_BLOCKED`, campos `media_url`/`mime_type` em `vesta_cast_resolved_item_t` e declarações de `vesta_cast_validate_public_https_url()` e `vesta_cast_is_allowed_mime()`.
- `main/vesta_cast.c` — validador estrito de URL HTTPS pública (sintático + faixas privadas/reservadas + resolução DNS anti-rebinding), allowlist de `mime_type`, zeroização de buffers (`mbedtls_platform_zeroize`) e despacho de `owner_library` sem logar URL.
- `main/vesta_cmd.c` — validação de `params.item` para ambos `source_kind: "catalog"` e `source_kind: "owner_library"`, mapeamento dos motivos fechados de rejeição/falha e zeroização de `cast_item` no `cleanup`.
- `main/vesta_version.h` e `CMakeLists.txt` — versão atualizada para `0.6.2-stage6`.
- `relatorios/antigravity/biblioteca-midia-owner-https-2026-12-28.md` *(novo)* — este relatório.

---

## 3. Contrato literal novo para o gateway (`device.media`)

- **Comando:** `"device.media"`
- **Target aceito** *(case-insensitive)*: `"sala-de-estar"`, `"sala de estar"`, `"chromecast"`, `"chromecast-sala"`, `"living-room"` *(Echo Dot retorna `unverified` / `closed_for_local_command` sem tentativa)*.
- **Campos em `params`:**
  - `"action"` *(obrigatório)*: `"play"` | `"stop"`
  - Em `"action": "play"`, aceita `"item"` (objeto tipado) **ou** `"media"` (atalho legado `demo-audio`/`demo-short`/`demo-video`), mutuamente exclusivos.
  - **Modo `"owner_library"` em `params.item`:**
    - `"item_id"` *(obrigatório)*: string `1..64` chars `[A-Za-z0-9._:-]`
    - `"title"` *(obrigatório)*: string `1..64` chars (sanitizado)
    - `"media_type"` *(obrigatório)*: `"audio"` | `"video"`
    - `"source_kind"` *(obrigatório)*: `"owner_library"`
    - `"media_url"` *(obrigatório)*: URL `https://` pública segura (`<= 511` chars, sem credenciais, sem host local/privado, porta omitida/`443`/`8443`)
    - `"mime_type"` *(obrigatório)*:
      - Para `"audio"`: `"audio/mpeg"`, `"audio/mp4"`, `"audio/aac"`, `"audio/ogg"`, `"audio/wav"`, `"audio/flac"`, `"audio/webm"`
      - Para `"video"`: `"video/mp4"`, `"video/webm"`, `"application/x-mpegURL"`, `"application/vnd.apple.mpegurl"`, `"application/dash+xml"`
    - `"stream_type"` *(opcional)*: `"buffered"` *(padrão)* | `"live"`
    - **Proibido em `owner_library`:** `catalog_id` ou qualquer campo extra.
  - **Modo `"catalog"` em `params.item`:** mantido idêntico (`item_id`, `title`, `media_type`, `source_kind: "catalog"`, `catalog_id`, opcionais `mime_type`, `stream_type`; proibido `media_url`).

### Motivos fechados de rejeição e falha

| `status` | `reason` | Significado |
|---|---|---|
| `rejected` | `unexpected_params` | Chave fora do contrato ou conflito de campos |
| `rejected` | `missing_action_param` | Campo `params.action` ausente |
| `rejected` | `unsupported_action` | `action` diferente de `play`/`stop` |
| `rejected` | `invalid_media_item` | Campo obrigatório ausente ou tipo/tamanho inválido em `params.item` |
| `rejected` | `unsupported_source_kind` | `source_kind` diferente de `"catalog"` e `"owner_library"` |
| `rejected` | `unsupported_catalog_id` | `catalog_id` fora da tabela fixa na flash |
| `rejected` | `media_type_mismatch` | `mime_type` fora da allowlist ou incompatível com `media_type`/`catalog_id` |
| `rejected` | `invalid_media_url` | `media_url` malformada, vazia, longa demais ou porta não permitida |
| `rejected` | `insecure_media_url_scheme` | Esquema diferente de `https://` (ex.: `http://`) |
| `rejected` | `media_url_embedded_credentials` | Credenciais embutidas na URL (`user:pass@host`) |
| `rejected` | `private_or_local_media_host` | Host `localhost`, TLD local, IPv6 literal, faixa IPv4 privada/reservada ou DNS resolvendo para IP privado |
| `failed` | `chromecast_unreachable` | Chromecast não localizado ou porta `8009` inacessível |
| `failed` | `media_load_failed` | Chromecast retornou `LOAD_FAILED` ou `INVALID_REQUEST` |
| `failed` | `chromecast_error` | Erro de transporte/TLS na sessão local Cast v2 |
| `unverified` | `receiver_launch_failed` | Default Media Receiver (`CC1AD845`) não retornou `transportId` |
| `unverified` | `playback_not_confirmed` | `LOAD` enviado mas `playerState == "PLAYING"` não confirmou |
| `unverified` | `stop_not_confirmed` | `STOP` enviado mas `RECEIVER_STATUS` não confirmou parada |
| `timeout` | `execution_timeout` | Operação excedeu o `timeout_ms` do envelope |

### Exemplo literal — Item do cadastro do dono (`owner_library`)

```json
{
  "version": 1,
  "command_id": "cmd-media-owner-01",
  "vesta_id": "vesta-443ae8",
  "command": "device.media",
  "target": "sala-de-estar",
  "timeout_ms": 15000,
  "expires_at": 1798485000,
  "params": {
    "action": "play",
    "item": {
      "item_id": "owner-track-01",
      "title": "Faixa do Cadastro",
      "media_type": "audio",
      "source_kind": "owner_library",
      "media_url": "https://media.exemplo.com/audio/faixa.mp3",
      "mime_type": "audio/mpeg",
      "stream_type": "buffered"
    }
  }
}
```

---

## 4. Testes na placa real (`COM6`) e resultados honestos

Compilação limpa com ESP-IDF `v5.5.7` sem avisos nem erros (`vesta_firmware.bin` = `0x125c20` bytes, 71% livres na `ota_0`), gravação via `idf.py -p COM6 flash` preservando NVS e chave ADB, e verificação de boot na serial `COM6`:

| Verificação realizada na placa real | Evidência capturada na serial (`COM6`) | Resultado |
|---|---|---|
| **Compilação limpa `0.6.2-stage6`** | `vesta_firmware.bin`: `0x125c20` bytes (71% livres em `ota_0`), zero warnings. | **PASS** |
| **Gravação preservando NVS, deduplicação e chave ADB** | `App version: 0.6.2-stage6`, `Dedup store restored from storage: 40/64 entries (0 interrupted in-flight)`, `Loaded persisted ADB RSA-2048 key from storage`, `Command worker initialized (queue_depth=8, stack=10240)`. | **PASS** |
| **Conexão Wi-Fi, SNTP, TLS e `SUBACK` honesto** | `SNTP clock synchronized: 2026-12-28T18:26:10Z` → `Certificate validated` → `SUBACK accepted for vesta/vesta-443ae8/cmd (msg_id=7430, granted_qos=1)` (LED azul fixo, unidade online). | **PASS** |
| **Reprodução ponta a ponta de item `owner_library` cadastrado no portal** | Ainda não exercitada pelo portal/gateway após a gravação da `0.6.2-stage6` (o fluxo Cast v2 `PLAYING` + `stop` já havia sido validado na placa real em 27/12/2026). Pendente de teste real com uma música/vídeo HTTPS cadastrado pelo dono. | **PENDENTE (teste portal/gateway)** |

---

## 5. Riscos

- **Redirecionamento HTTP no servidor de mídia externo:** a Vesta valida a URL original e sua resolução DNS contra faixas privadas/locais antes de enviar o `LOAD`, mas quem faz o download efetivo da mídia é o Chromecast; URLs que dependam de cookies de sessão, tokens privados ou redirecionamentos incompatíveis com o Default Media Receiver (`CC1AD845`) retornarão `failed` (`media_load_failed`).
- **CORS em streams HLS/DASH:** streams `.m3u8` / `.mpd` exigem cabeçalhos CORS habilitados no servidor público para o Default Media Receiver reproduzir; MP3 e MP4 diretos são os formatos mais previsíveis.
- **Tempo de resolução DNS (`getaddrinfo`):** em caso de DNS lento, a checagem anti-rebinding consome parte do orçamento `VESTA_CAST_MAX_BUDGET_MS` (`11000 ms`).

---

## 6. O que ficou fora do escopo

- Reprodução de links de páginas HTML (YouTube, Spotify, Netflix, etc. — exigem integração dedicada, não mídia direta).
- Reprodução de arquivos hospedados em IP privado da LAN ou via `http://` sem TLS.
- Controle de volume, pausa ou busca em linha do tempo.
- Novos comandos fora da lista fechada, proxy genérico ou ativação de eFuses.
- Criação de tag ou release no GitHub.
