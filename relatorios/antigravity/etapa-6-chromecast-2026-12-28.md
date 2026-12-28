# Relatório — Etapa 6 (Chromecast "Sala de estar" — `device.media` sobre Google Cast v2 Local)

- **Data do relatório:** 28/12/2026 *(testes físicos realizados em 27/12/2026, horário de São Paulo)*
- **Commit base:** `7183424` (sobre o trabalho consolidado da Etapa 5 em `0.6.0-stage6`)
- **Versão do firmware:** `0.6.0-stage6` (Protocolo v1)
- **ESP-IDF fixado:** `v5.5.7` (Espressif EIM CLI)
- **Hardware testado:** ESP32-S3 N16R8 (`COM6`, rev `v0.2`, 16 MB Flash QIO, 8 MB Octal PSRAM, identidade de hardware `vesta-443ae8`)
- **Regras preservadas:** nenhuma credencial, IP, MAC ou SSID em log nem neste relatório; sem URL livre, sem endereço livre, sem shell livre e sem interpolação; nenhum proxy genérico; nenhum eFuse ativado; validade curta (`expires_at <= now + 300` s); confirmação de vínculo honesta após `SUBACK`; deduplicação persistente mantida; Echo Dot fechado sem tentativa.

---

## 1. O que foi feito

Foi implementado o controle local do **Chromecast (`Sala de estar`)** diretamente pela Vesta via **Google Cast v2 (protobuf `CastMessage` sobre TLS local na porta `8009`)**, sem bibliotecas pesadas externas e sem celular intermediário:

1. **Módulo cliente Google Cast v2 nativo (`main/vesta_cast.h`, `main/vesta_cast.c`):**
   - Encoder/decoder protobuf enxuto para `CastMessage` (campos `protocol_version`, `source_id`, `destination_id`, `namespace`, `payload_type`, `payload_utf8`) e framing de 4 bytes big-endian sobre TLS (`mbedTLS`, estruturas alocadas no heap).
   - **Tabela fixa de conteúdos gravada na flash (`.rodata`), sem URL arbitrária nem interpolação:**
     - `demo-video` (vídeo demo MP4)
     - `demo-short` (vídeo curto demo MP4)
     - `demo-audio` (áudio demo MP3)
   - **Rotina "estado primeiro":** antes de agir, a Vesta conecta ao `receiver-0` e envia `GET_STATUS`, registrando `initial_state` (`idle` ou `playing_app`).
   - **Ação `play` com confirmação real de reprodução:** lança o Default Media Receiver nativo (`CC1AD845`) caso ainda não esteja ativo, aguarda o `transportId`, envia `CONNECT` + `LOAD` com item da tabela fixa em flash e aguarda `MEDIA_STATUS` do próprio Chromecast confirmando `playerState == "PLAYING"`. Só retorna `status: "success"` (`state_confirmed: true`) mediante confirmação real de `PLAYING`; em `LOAD_FAILED` ou timeout retorna honestamente `unverified` ou `timeout`.
   - **Ação `stop` com confirmação real de parada:** se já estiver ocioso confirma imediatamente; se houver sessão ativa envia `STOP` com o `sessionId` atual e só retorna `status: "success"` após `RECEIVER_STATUS` confirmar encerramento da sessão.
   - **Correção de timeout de I/O Cast v2 (aplicada após o 1º teste):** `cast_bio_recv()` e `cast_bio_send()` ajustados para passos de `500 ms` retornando `WANT_READ`/`WANT_WRITE` enquanto houver orçamento em `deadline_us` (em vez de abortar no primeiro step de `2000 ms`), permitindo aguardar os ~2,5–4,5 s que o Chromecast leva para carregar o `CC1AD845` e devolver o `transportId`.

2. **Localização local em RAM e comando fechado `device.media` (`main/vesta_discovery.h`, `main/vesta_discovery.c`, `main/vesta_cmd.h`, `main/vesta_cmd.c`):**
   - Adicionada `vesta_discovery_locate_chromecast()` usando cache em RAM + mDNS (`_googlecast._tcp.local`) + SSDP, mantendo o endereço exclusivamente na RAM volátil da Vesta.
   - Adicionado `VESTA_CMD_DEVICE_MEDIA` (`device.media`) à lista fechada, aceitando apenas `target` Chromecast (`chromecast`, `sala-de-estar`, `sala de estar`, `chromecast-sala`, `living-room`) e `params` restrito a `action` (`play`/`stop`) e `media` opcional (da tabela fixa, apenas em `play`).
   - Pilha da tarefa trabalhadora `vesta_cmd_wk` elevada para `10240` bytes para folga segura durante o handshake TLS local, com teto `VESTA_CAST_MAX_BUDGET_MS = 11000 ms` sempre abaixo de `timeout_ms`.
   - Echo Dot segue bloqueado em `device.media` (`unverified` / `closed_for_local_command`), sem tentativa de rede.

---

## 2. Arquivos criados e alterados

- `main/vesta_cast.h` e `main/vesta_cast.c` *(novos)* — cliente Google Cast v2 (protobuf + TLS local porta `8009`), tabela fixa de mídias em `.rodata`, rotina estado-primeiro, `play` com confirmação `PLAYING` e `stop` com confirmação `RECEIVER_STATUS`.
- `main/vesta_discovery.h` e `main/vesta_discovery.c` — `vesta_discovery_locate_chromecast()` e aliases de `Sala de estar` para Chromecast, sem expor IP/MAC/SSID.
- `main/vesta_cmd.h` e `main/vesta_cmd.c` — adição de `VESTA_CMD_DEVICE_MEDIA` (`device.media`), validação estrita de `params`, pilha do worker de 10 KB e bloqueio do Echo Dot.
- `main/CMakeLists.txt` — inclusão de `vesta_cast.c`.
- `main/vesta_version.h` e `CMakeLists.txt` — versão atualizada para `0.6.0-stage6`.
- `relatorios/antigravity/etapa-6-chromecast-2026-12-28.md` *(novo)* — este relatório.

---

## 3. Testes na placa real (`COM6`) e resultados honestos (27/12/2026)

Compilação limpa com ESP-IDF `v5.5.7` (`vesta_firmware.bin` = `0x124500` bytes, 71% livres na `ota_0`), gravação em `COM6` preservando NVS e chave ADB. Testes executados pelo Ebraim via WhatsApp → gateway → Vesta na rede real da casa:

| Cenário / Horário (-03) | Evidência capturada na serial (`COM6`) e confirmação física | Tempo na Vesta | Resultado |
|---|---|---|---|
| **1º teste (antes da correção de timeout) — `16:21:40` (`play`)** | `16:21:40` `pre-check: initial_state=idle action=play` → `16:21:42` `Default Media Receiver did not report transportId` → `status=unverified`. Foto da TV mostrou o símbolo azul de transmissão do Chromecast (provando que o `LAUNCH` chegou), mas o step de `2000 ms` abortou antes do `transportId`. | `2,79 s` | **UNVERIFIED** (causa diagnosticada e corrigida) |
| **Reteste 1 (após correção) — `16:35:30` (`play`, `demo-video`)** | `16:35:30` `Accepted` → `16:35:32` `pre-check: initial_state=idle action=play` → `16:35:34` `Default Media Receiver ready; sending LOAD for media=demo-video` → `LOAD sent (media=demo-video), but PLAYING not confirmed (state=load_failed)` → `Completed ... status=unverified`. | `4,73 s` | **UNVERIFIED** (honesto: `LOAD` entregue, mídia recusada pelo Chromecast com `load_failed`) |
| **Reteste 2 (após correção) — `16:36:12` (`play`, `demo-audio`)** | `16:36:12` `Accepted` → `16:36:13` `pre-check: initial_state=playing_app action=play` → `Default Media Receiver ready; sending LOAD for media=demo-audio` → **`16:36:15` `Chromecast playback confirmed (media=demo-audio, state=playing)`** → **`Completed ... status=success`**. | **`2,62 s`** | **PASS** (confirmado `playerState=PLAYING` pelo próprio Chromecast) |
| **Reteste 3 (após correção) — `16:37:35` (`stop`)** | `16:37:35` `Accepted` → `16:37:36` `pre-check: initial_state=playing_app action=stop` → **`16:37:36` `Chromecast stop confirmed by receiver status`** → **`Completed ... status=success`**. **Ebraim confirmou fisicamente que parou na TV.** | **`0,89 s`** | **PASS** (confirmado pelo `RECEIVER_STATUS` e fisicamente) |
| **Auditoria de privacidade e logs** | Nenhum IP, MAC, SSID ou credencial apareceu nos logs seriais nem nas respostas enviadas ao gateway. | — | **PASS** |

---

## 4. Riscos

- **Falha de carregamento em mídia específica (`demo-video` → `load_failed`):** o Default Media Receiver (`CC1AD845`) recebeu o `LOAD` mas retornou `LOAD_FAILED` para o vídeo `demo-video` no Chromecast da casa (possível restrição de codec/TLS externo ou política do receptor para aquele arquivo), enquanto `demo-audio` confirmou `PLAYING` em `2,62 s`. Recomenda-se revisar o item `demo-video` da tabela fixa caso se deseje vídeo demo além do áudio já validado.
- **Certificado local autoassinado na porta `8009`:** na conexão estritamente local na LAN com o Chromecast usa-se `MBEDTLS_SSL_VERIFY_NONE` (padrão do Cast v2, pois o Chromecast gera certificado efêmero próprio); a verificação estrita de certificado do broker MQTT/TLS permanece intacta e separada.
- **Cache em RAM:** se o Chromecast mudar de endereço na rede, um novo `device.discover` atualiza o cache local.

---

## 5. O que ficou fora do escopo

- Reprodução de URLs livres, YouTube/Spotify/Netflix ou integração com Google Home (planejada para a Frente 3).
- Controle de volume, pausa/retomada ou busca em linha do tempo.
- Proxy genérico ou qualquer comando fora da lista fechada.
- Controle local do Echo Dot (permanece fechado sem tentativa).
- Ativação de eFuses, Secure Boot ou Flash Encryption.
- Criação de tag ou release no GitHub.
