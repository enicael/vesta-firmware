# Relatório — Pacote de Correções da Auditoria (Etapa 2 e Portal com Scan)

- **Data:** 26/12/2026
- **Commit base:** `b66ae76` (`feat(portal): escaneia redes Wi-Fi 2.4 GHz clicaveis com sinal, seguranca e modo manual no SoftAP`)
- **Versão do firmware:** `0.2.0-stage2` (mantida; pacote estritamente delimitado às 4 correções da auditoria)
- **ESP-IDF fixado:** `v5.5.7` (Espressif EIM CLI)
- **Hardware testado:** ESP32-S3 N16R8 (`COM6`, rev `v0.2`, 16 MB Flash QIO, 8 MB Octal PSRAM, MAC `28:84:85:44:3a:e8`)
- **Regras preservadas:** nenhuma credencial em log nem no relatório, nenhum proxy genérico, lista fechada de comandos intacta, nenhum eFuse ativado.

---

## 1. O que foi feito

Foram aplicadas, na ordem solicitada e sem alterar o restante do firmware, as 4 correções apontadas na auditoria sobre a Etapa 2 e o portal de provisionamento com scan:

### 1.1. Confirmação de vínculo honesta (aguardando `SUBACK` com QoS válido)
- **Problema anterior:** o firmware confirmava o vínculo (`confirmed = 1`), fechava o SoftAP, publicava disponibilidade e acendia o LED azul imediatamente em `MQTT_EVENT_CONNECTED`, antes de verificar se o broker autorizou a assinatura do tópico de comandos `vesta/<device_id>/cmd`.
- **Correção aplicada:**
  - Em `main/vesta_mqtt.c`, `MQTT_EVENT_CONNECTED` apenas envia `esp_mqtt_client_subscribe(s_client, s_topic_cmd, 1)`, guarda o `msg_id` (`s_cmd_sub_msg_id`) e aguarda o `SUBACK` sem acender LED azul nem confirmar o vínculo.
  - No novo tratamento de `MQTT_EVENT_SUBSCRIBED`, o firmware valida que `event->msg_id == s_cmd_sub_msg_id`, que há return code no payload (`event->data != NULL && event->data_len >= 1`), que `error_type != MQTT_ERROR_TYPE_SUBSCRIBE_FAILED` e que o QoS concedido é válido (`granted_qos <= 2`, rejeitando `0x80` / falha ACL).
  - Somente após `SUBACK` aceito com QoS válido o firmware publica `{"online":true}` em `availability`, acende o LED azul fixo (`VESTA_LED_CONNECTED`) e dispara `VESTA_MQTT_STATE_CONNECTED` — o qual em `main/main.c` persiste `confirmed = 1` na NVS e encerra o SoftAP.
  - Se o `SUBACK` for recusado (ex.: `rc=0x80` por ACL) ou o envio de `SUBSCRIBE` falhar, o firmware mantém o LED fora do estado conectado, pulsa erro (`VESTA_LED_ERROR`), emite `VESTA_MQTT_STATE_AUTH_ERROR`, mantém o SoftAP aberto sem persistir `confirmed` e atualiza o portal para o estado `mqtt_auth_failed` (`VESTA_PROV_MQTT_AUTH_FAILED`) com mensagem explícita de erro de autorização MQTT/ACL.
  - `vesta_mqtt_is_connected()` agora exige `s_mqtt_connected && s_cmd_subscribed`.

### 1.2. Identidade da unidade travada ao hardware
- **Problema anterior:** o campo *Identificador da Vesta* do portal HTML permitia editar o `device_id` via `POST /save`, e `vesta_config_load()` aceitava qualquer string presente na NVS sem validar o formato.
- **Correção aplicada:**
  - Adicionada `vesta_config_is_valid_device_id()` em `main/vesta_config.c` / `main/vesta_config.h`, exigindo exatamente 12 caracteres no padrão `vesta-` seguido de 6 dígitos hexadecimais minúsculos (`[0-9a-f]{6}`).
  - Em `vesta_config_load()`, o `device_id` lido da NVS é validado contra o padrão esperado; caso esteja fora do padrão, o firmware ignora o valor inválido e regenera a identidade a partir do MAC de hardware (`vesta_config_get_default_device_id()`).
  - `vesta_config_save()` também valida `vesta_config_is_valid_device_id(cfg->device_id)` como defesa em profundidade.
  - Em `main/vesta_wifi.c`, o portal (`GET /`) sempre exibe a identidade derivada do hardware (`vesta-443ae8` nesta unidade) em campo somente leitura (`readonly`, sem `name='devid'`), e o handler `POST /save` rejeita com `HTTP 400` qualquer tentativa forjada de enviar `devid` divergente da identidade do hardware.

### 1.3. Validade curta de comando (`expires_at <= now + 300`)
- **Regra contratual para o gateway:**
  - **O firmware passa a rejeitar qualquer comando cujo `expires_at` seja superior a `now + 300` segundos (janela máxima de 5 minutos a partir do relógio sincronizado via SNTP).**
  - **O gateway NUNCA deve emitir comando eterno nem com expiração longa** (ex.: horas, dias ou `INT64_MAX`); todo envelope emitido deve carregar `expires_at` curto e limitado a no máximo `now + 300` segundos.
- **Implementação em `main/vesta_cmd.c`:**
  - Definida a constante `VESTA_CMD_MAX_EXPIRY_WINDOW_S = 300LL`.
  - Logo após a verificação de comando já expirado (`now >= env->expires_at`), o firmware verifica `if (env->expires_at > now + VESTA_CMD_MAX_EXPIRY_WINDOW_S)` e publica rejeição no mesmo formato padronizado das demais rejeições (`status: "rejected"`, `reason: "expires_at_too_far"`, com `version`, `command_id`, `vesta_id`, `command`, `target`, `timestamp`) e pulso no LED de erro (`VESTA_LED_ERROR`).

### 1.4. Execução de comandos fora do handler MQTT (`MQTT_EVENT_DATA`)
- **Problema anterior:** `MQTT_EVENT_DATA` chamava `vesta_cmd_handle_message()` de forma síncrona dentro da task interna do cliente `esp-mqtt`, bloqueando o loop MQTT durante parse JSON, escrita de deduplicação em NVS e execução do comando.
- **Correção aplicada:**
  - Em `main/vesta_cmd.c` / `main/vesta_cmd.h`, criada a inicialização `vesta_cmd_init()` (invocada em `app_main()` em `main/main.c`), que instancia uma fila FreeRTOS (`s_cmd_queue`, profundidade `8`) e uma tarefa trabalhadora dedicada (`vesta_cmd_wk`, pilha de `6144` bytes, prioridade `5`).
  - No `MQTT_EVENT_DATA`, `vesta_cmd_handle_message()` executa apenas checagem O(1) do tópico esperado (`vesta/<channel_vesta_id>/cmd`), copia os dados para um job no heap e enfileira de forma não bloqueante (`xQueueSend(..., 0)`), retornando imediatamente para não travar keepalive (`PINGREQ`/`PINGRESP`) nem reconexão.
  - A tarefa trabalhadora `vesta_cmd_wk` realiza toda a validação do envelope, deduplicação persistente em `storage`, verificação de expiração, publicação das respostas intermediárias (`received` e `processing`), execução de `system.status` (mantendo resposta e cálculo de `verified` inalterados) e publicação da resposta final.
  - Em `main/vesta_mqtt.c`, `vesta_mqtt_publish_resp()` e `vesta_mqtt_stop()` passaram a sincronizar o acesso ao handle `s_client` por mutex (`s_client_lock`, nunca adquirido dentro de `mqtt_event_handler` para evitar deadlock AB-BA), garantindo publicação thread-safe a partir da tarefa trabalhadora.

---

## 2. Arquivos alterados

- `main/main.c` — inicialização do worker de comandos (`vesta_cmd_init()`) e tratamento de `VESTA_MQTT_STATE_AUTH_ERROR` mantendo o SoftAP aberto com estado `VESTA_PROV_MQTT_AUTH_FAILED`.
- `main/vesta_mqtt.h` — adição de `VESTA_MQTT_STATE_AUTH_ERROR`.
- `main/vesta_mqtt.c` — confirmação condicionada a `MQTT_EVENT_SUBSCRIBED` com `msg_id` e QoS concedido válidos (`<= 2`), publicação de `availability` e LED azul somente após `SUBACK` aceito, sinalização de erro MQTT/ACL em `SUBACK` recusado e mutex `s_client_lock` para publicação thread-safe.
- `main/vesta_config.h` — declaração de `vesta_config_is_valid_device_id()`.
- `main/vesta_config.c` — implementação da validação `vesta-<6 hex minúsculos>`, regeneração automática a partir do hardware em `vesta_config_load()` quando fora do padrão e guarda em `vesta_config_save()`.
- `main/vesta_wifi.h` — adição de `VESTA_PROV_MQTT_AUTH_FAILED`.
- `main/vesta_wifi.c` — exibição de `mqtt_auth_failed` no `/status` e banner de erro no portal, campo *Identificador da Vesta* travado em modo somente leitura derivado do hardware e rejeição (`HTTP 400`) de tentativa de alteração via formulário `POST /save`.
- `main/vesta_cmd.h` — declaração de `vesta_cmd_init()`.
- `main/vesta_cmd.c` — regra `expires_at > now + 300` (`expires_at_too_far`), fila FreeRTOS (`VESTA_CMD_QUEUE_DEPTH = 8`) e tarefa trabalhadora (`vesta_cmd_wk`, stack `6144` bytes) desacoplando a execução de `MQTT_EVENT_DATA`.
- `relatorios/antigravity/auditoria-mandy-etapa2-2026-12-26.md` *(novo)* — este relatório.

---

## 3. Testes na placa real (`COM6`) e resultado

Compilação limpa com ESP-IDF `v5.5.7` sem avisos nem erros (`vesta_firmware.bin` = `0x119070` bytes, 73% livres na partição `ota_0`), flash limpa (`idf.py -p COM6 erase-flash flash`) na placa ESP32-S3 (`MAC 28:84:85:44:3a:e8`) e provisionamento físico real realizado pelo Ebraim via portal `http://192.168.4.1/` na rede doméstica `RODRIGUES_2G` apontando para `mqtts://mqtt.webcontato.app.br:8883` com conta MQTT dedicada da unidade autorizada pela ACL, com captura contínua da serial em `COM6`:

| Etapa validada na placa real | Evidência capturada na serial (`COM6`) / observação física e no broker | Resultado |
|---|---|---|
| Boot limpo e inicialização do worker de comandos | `vesta_cmd: Command worker initialized (queue_depth=8, stack=6144)` e `vesta_cfg: No provisioning config in NVS (device_id=vesta-443ae8)` | **PASS** |
| Abertura do SoftAP `APSTA` | `vesta_wifi: Temporary SoftAP active (APSTA): SSID=Vesta-Setup-3AE8 (portal http://192.168.4.1/, httpd_stack=8192)` | **PASS** |
| Scan Wi-Fi 2,4 GHz e envio do formulário (`POST /save`) | `Portal Wi-Fi 2.4 GHz scan completed: 13 unique network(s) found` → `Provisioning POST /save httpd stack high-water mark: 5244 bytes free (of 8192)` (64% de folga na pilha); `device_id=vesta-443ae8` preservado sem edição | **PASS** |
| Conexão Wi-Fi na rede `RODRIGUES_2G` | Portal exibiu *testando Wi-Fi* → `connected with RODRIGUES_2G, aid = 5, channel 8, BW20`, `WPA2-PSK, rssi: -78` → `Wi-Fi STA connected, IP: 192.168.0.37` | **PASS** |
| Sincronização SNTP e validação de certificado TLS | Portal exibiu *Wi-Fi conectado, sincronizando relógio* → `SNTP clock synchronized: 2026-12-27T00:42:54Z` → portal exibiu *relógio sincronizado, conectando ao broker MQTT/TLS* → `Certificate validated (cross-signed copy of a trusted root)` | **PASS** |
| Confirmação honesta condicionada ao `SUBACK` (Correção 1) | `21:42:58` `MQTT/TLS connected; awaiting SUBACK for vesta/vesta-443ae8/cmd (QoS 1, msg_id=46380)` → `21:42:59` `SUBACK accepted for vesta/vesta-443ae8/cmd (msg_id=46380, granted_qos=1)` → somente depois `Provisioning binding marked CONFIRMED in NVS` e `Provisioning state -> confirmed` | **PASS** |
| Encerramento do SoftAP, LED e confirmação no broker | `21:43:01` `mode : sta (28:84:85:44:3a:e8)` → `Binding confirmed: temporary SoftAP closed, running in STA-only mode`. Observado fisicamente: portal confirmou vínculo, rede temporária encerrada e **LED azul fixo**. Nos logs do broker, a placa conectou via TLS às `21:42:58 -03` de `26/12/2026` como `vesta-443ae8` e permaneceu online | **PASS** |
| Auditoria de logs sem credenciais | Nenhuma senha Wi-Fi, usuário/senha/token MQTT ou senha do SoftAP apareceu nos logs seriais | **PASS** |

---

## 4. Riscos

- **Caminho de recusa de `SUBACK` (`0x80` / ACL) validado por inspeção de código, não disparado no teste positivo:** como a conta MQTT testada no broker estava autorizada pela ACL para assinar `vesta/vesta-443ae8/cmd` com `granted_qos=1`, o teste físico comprovou o fluxo honesto aguardando `SUBACK` antes de confirmar, mas o ramo de recusa (`rc=0x80` → `mqtt_auth_failed` mantendo o SoftAP aberto) ainda não foi exercitado com um usuário deliberadamente sem permissão ACL no broker.
- **Testes de comando ponta a ponta via broker (`expires_at > now + 300` e fila do worker):** a inicialização da fila/worker (`vesta_cmd_wk`) foi comprovada em boot real e a lógica de rejeição `expires_at_too_far` e execução assíncrona foi revisada em código e compilada sem avisos; vale incluir um teste funcional disparando comandos `system.status` válidos e com `expires_at` acima de `now + 300` pelo gateway na próxima bateria de testes MQTT.
- **Fila cheia (`VESTA_CMD_QUEUE_DEPTH = 8`):** sob rajadas acima de 8 comandos simultâneos antes do esvaziamento pelo worker, mensagens excedentes são descartadas com aviso em log para proteger a memória e o keepalive MQTT; o gateway deve controlar taxa de envio por unidade.
- **Sinal Wi-Fi limítrofe (`-78 dBm`) no ponto de bancada:** manteve conexão estável durante todo o teste, mas merece atenção em operação prolongada.

---

## 5. O que ficou fora do escopo (intocado conforme instrução)

- Derivação da senha do SoftAP a partir do MAC.
- Refinamentos adicionais do scan Wi-Fi no portal.
- Alterações de limites de strings no firmware.
- Cálculo do campo `verified` do comando `system.status`.
- Implementação de OTA (`firmware.update`).
- Ativação de eFuses, Secure Boot ou Flash Encryption.
- Criação de tag ou release no GitHub (apenas commit descritivo contendo código e relatório).
