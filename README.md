# Projeto Vesta

Firmware ESP32-S3 do dongle que dá ao assistente Muse acesso à casa.

**Muse pensa. Vesta executa. A casa responde.**

- `docs/especificacao-v0.md` — especificação do firmware v0
- `docs/incrementos-v0-1.md` — incrementos técnicos v0.1
- `docs/prompt-antigravity-v0.md` — prompt de implementação
- `docs/prompt-codex-v0.md` — prompt de auditoria

## Versões fixadas

- **Hardware alvo:** ESP32-S3 N16R8 (16 MB Flash QIO + 8 MB Octal PSRAM)
- **ESP-IDF:** `v5.5.7` (instalado via Espressif EIM CLI `0.23.4`, commit `90072eb93770b5edeea9fe97456a240fc71645fd`)
- **Componentes oficiais:** `espressif/led_strip` `3.0.1` (travado em `main/idf_component.yml` e `dependencies.lock`)
- **Tabela de partições (`partitions.csv`):** A/B OTA (`ota_0` 4 MB, `ota_1` 4 MB) + `nvs` (32 KB) + `storage` (64 KB NVS isolado para deduplicação persistente e cadastro)
- **Segurança de bancada:** `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; eFuses irreversíveis, Secure Boot e Flash Encryption permanecem desativados nesta placa de desenvolvimento.

## Compilação e gravação (Windows PowerShell)

```powershell
. "C:\Espressif\tools\Microsoft.v5.5.7.PowerShell_profile.ps1"
idf.py set-target esp32s3
idf.py build
idf.py -p COM6 flash monitor
```

Produto independente, sem afiliação oficial com Meta, Facebook, WhatsApp ou Muse.
