# Relatório — Melhoria do Portal de Configuração SoftAP (Scan Wi-Fi 2,4 GHz)

- **Data:** 26/12/2026
- **Versão do firmware:** `0.2.0-stage2` (mantida; alteração delimitada apenas ao portal de configuração)
- **ESP-IDF fixado:** `v5.5.7` (Espressif EIM CLI)
- **Hardware testado:** ESP32-S3 N16R8 (`COM6`, rev `v0.2`, 16 MB Flash QIO, 8 MB Octal PSRAM, MAC `28:84:85:44:3a:e8`)
- **Regras preservadas:** nenhuma credencial em log, nenhum proxy genérico, lista fechada de comandos intacta, protocolo/MQTT/ACL intocados, nenhum eFuse ativado.

---

## 1. O que foi feito

Após o teste real em casa (26/12/2026), onde a digitação manual do SSID da rede doméstica (`RODRIGUES_2G`) dificultou o provisionamento pelo portal, o portal de configuração SoftAP (`http://192.168.4.1/`) foi aprimorado exclusivamente em `main/vesta_wifi.c`:

1. **Endpoint `GET /scan` (JSON) para escaneamento 2,4 GHz em modo `WIFI_MODE_APSTA`:**
   - Executa `esp_wifi_scan_start()` em todos os canais 2,4 GHz (`show_hidden = false`, tempo ativo de 100 ms por canal para manter o cliente conectado ao SoftAP estável durante o scan).
   - Protegido por mutex dedicado (`s_scan_lock`) e guarda de estado para não interferir quando há tentativa de conexão Wi-Fi em andamento (`VESTA_PROV_TESTING_WIFI`).
   - Aloca os buffers de leitura e resposta JSON no **heap** (`calloc`), preservando a margem de pilha do servidor HTTP (`httpd_stack = 8192`).
   - Deduplica múltiplos BSSIDs do mesmo SSID mantendo o registro de **maior RSSI** e ordena a lista do sinal mais forte para o mais fraco (até 20 redes únicas).
   - Escapa SSIDs de forma segura em JSON (`json_escape`) e registra em log apenas a quantidade de redes encontradas, sem credenciais nem SSIDs de vizinhos.

2. **Lista clicável no portal HTML (`GET /`) com força do sinal e tipo de segurança:**
   - O portal carrega a lista automaticamente ao abrir via `fetch('/scan')` e oferece botão **Atualizar** para re-escanear.
   - Cada item exibe **nome da rede (SSID)**, **força do sinal** (`Excelente` / `Bom` / `Regular` / `Fraco` + valor em `dBm`), **canal** e **tipo de segurança** (`Aberta`, `WEP`, `WPA`, `WPA2`, `WPA/WPA2`, `WPA2/WPA3`, `WPA3`, `Enterprise`, `OWE`, `WAPI`, etc.).
   - Redes que anunciam **WPA3 puro** (`WIFI_AUTH_WPA3_PSK`, `WIFI_AUTH_WPA3_ENT_192`, `WIFI_AUTH_WPA3_EXT_PSK`) recebem destaque visual (`WPA3 puro`) e aviso explícito ao serem selecionadas, auxiliando o diagnóstico caso o roteador barre a placa e precise ser ajustado para modo misto `WPA2/WPA3`.
   - Ao tocar em uma rede da lista, o portal preenche o campo `ssid` automaticamente, exibe o resumo da rede selecionada, oculta o campo manual de SSID e move o foco diretamente para **Senha Wi-Fi** (pedindo apenas a senha; em rede aberta informa que a senha pode ficar em branco).
   - Renderização segura no navegador via `textContent` (evitando XSS por SSIDs com caracteres especiais/HTML).

3. **Campo manual de SSID preservado para rede oculta:**
   - Botão **Rede oculta ou digitar nome manualmente** (e botão **Digitar manual** na caixa de rede selecionada) reabre o campo editável `<input id="ssid" name="ssid">` com foco imediato.
   - Sem JavaScript (fallback), o formulário continua funcional com o campo manual visível.

4. **Otimização de envio do HTML em chunks:**
   - `setup_get_handler` passou a usar `httpd_resp_send_chunk()` com cabeçalho/CSS e script estáticos em flash (`.rodata`) e apenas o miolo dinâmico em heap, reduzindo uso de RAM e eliminando risco de truncamento.

---

## 2. Arquivos alterados

- `main/vesta_wifi.c` — adição de `GET /scan` (`setup_scan_handler`), mapeamento de `wifi_auth_mode_t` (`authmode_to_str`), deduplicação/ordenação por RSSI, `json_escape`, `s_scan_lock` e interface HTML/CSS/JS clicável com seleção automática de SSID, aviso de WPA3 puro e alternativa manual para rede oculta.
- `relatorios/antigravity/portal-wifi-scan-2026-12-26.md` *(novo)* — este relatório.

Nenhum outro arquivo de firmware (`main.c`, `vesta_cmd.*`, `vesta_mqtt.*`, `vesta_config.*`, `vesta_dedup.*`, `vesta_led.*`, `vesta_time.*`, `vesta_factory_reset.*`, `sdkconfig.defaults`, `partitions.csv`) foi modificado.

---

## 3. Testes na placa real (`COM6`) e resultado

Compilação limpa com ESP-IDF `v5.5.7` (`vesta_firmware.bin` = `0x118670` bytes, 73% livres na partição `ota_0`), gravação via `idf.py -p COM6 flash` e teste completo na placa física ESP32-S3 (`MAC 28:84:85:44:3a:e8`) usando o celular no portal `http://192.168.4.1/` com captura serial contínua em `COM6`:

| Cenário testado na placa real | Evidência capturada na serial (`COM6`) / observação física | Resultado |
|---|---|---|
| Boot e abertura do SoftAP `APSTA` | `Temporary SoftAP active (APSTA): SSID=Vesta-Setup-3AE8 (portal http://192.168.4.1/, httpd_stack=8192)` | **PASS** |
| Conexão do celular ao SoftAP | `station: fa:13:59:65:a9:34 join, AID=1` → `DHCP server assigned IP to a client, IP is: 192.168.4.2` | **PASS** |
| Scan de redes Wi-Fi 2,4 GHz via portal (`GET /scan`) | `Portal Wi-Fi 2.4 GHz scan completed: 13 unique network(s) found` — lista exibida no celular com nome, sinal e segurança, sem derrubar o SoftAP | **PASS** |
| Seleção da rede `RODRIGUES_2G` e envio (`POST /save`) | `Provisioning POST /save httpd stack high-water mark: 5456 bytes free (of 8192)` (66,6% de folga na pilha) | **PASS** |
| Conexão Wi-Fi na rede de casa (`RODRIGUES_2G`) | `connected with RODRIGUES_2G, aid = 6, channel 8, BW20`, `security: WPA2-PSK, rssi: -78` → `Wi-Fi STA connected, IP: 192.168.0.37` | **PASS** |
| Sincronização SNTP + validação TLS + MQTT | `SNTP clock synchronized: 2026-12-26T22:11:00Z` → `Certificate validated` → `MQTT/TLS connected; subscribing to vesta/vesta-443ae8/cmd (QoS 1)` | **PASS** |
| Confirmação de vínculo, fechamento do SoftAP e LED | `Provisioning binding marked CONFIRMED in NVS` → `mode : sta (28:84:85:44:3a:e8)` → `Binding confirmed: temporary SoftAP closed, running in STA-only mode`. Confirmado fisicamente pelo Ebraim: portal exibiu vínculo confirmado, rede temporária encerrada e **LED azul fixo** | **PASS** |
| Auditoria de logs sem credenciais | Nenhuma senha Wi-Fi, usuário MQTT, senha/token MQTT ou senha do SoftAP apareceu nos logs seriais | **PASS** |

---

## 4. Riscos

- **Sinal RSSI limítrofe (`-78 dBm`) no local do teste:** a rede `RODRIGUES_2G` conectou com estabilidade no canal 8 a `-78 dBm`; se a placa ficar em ponto mais distante do roteador, vale observar estabilidade de reconexão.
- **Redes WPA3 puro com roteadores restritivos:** o portal agora sinaliza visualmente redes `WPA3 puro` para diagnóstico rápido, mas a política de aceitação do roteador ainda depende da configuração do próprio AP (modo misto `WPA2/WPA3` continua sendo o mais compatível).
- **Desconexão momentânea de socket HTTP (`httpd_sock_err: error in recv : 104`):** durante o uso em celular no portal, navegadores móveis fecham conexões keep-alive ociosas com RST (`errno 104`), gerando aviso inofensivo no log do `esp_http_server`, sem impacto funcional.
- **Uso de scan em modo `APSTA`:** o scan ativo de 100 ms/canal manteve o cliente conectado sem quedas no teste real, mas em ambientes com congestionamento severo o cliente móvel pode precisar acionar o botão **Atualizar** caso a requisição expire.

---

## 5. O que ficou fora do escopo

- Alterações de protocolo, envelope de comandos, lista fechada de comandos, deduplicação, MQTT, ACL, SNTP, LED ou reset físico.
- Redirecionamento DNS de portal cativo (abertura automática do portal ao conectar no SoftAP).
- Suporte a upload de certificado CA PEM customizado pelo formulário HTML.
- Criação de tag ou release no GitHub (conforme solicitado: apenas commit descritivo com o relatório).
- Ativação de eFuses irreversíveis, Secure Boot ou Flash Encryption.
