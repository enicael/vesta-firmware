# Projeto Vesta — Prompt de implementação v0 para o Antigravity

Copiar e colar no Antigravity, junto da especificação v0 e dos incrementos v0.1.

---

Você vai implementar o firmware v0 do Projeto Vesta, um dongle ESP32-S3 N16R8 que recebe comandos nomeados de um servidor central por conexão permanente de saída e executa na rede local, confirmando com estado verificado.

Regras do projeto:
1. A especificação anexa é o contrato. Não invente escopo, não adicione integração pesada na placa, não crie proxy genérico para a rede local.
2. Base: ESP-IDF oficial, componentes oficiais sempre que existirem. Fixe versões e documente.
3. Transporte: MQTT sobre TLS, conexão iniciada pela Vesta, sem abrir porta no roteador. QoS 1, Last Will, reconexão com backoff e jitter, ACL individual por aparelho.
4. Comandos fechados e tipados, em inglês técnico no protocolo: system.status, device.discover, device.presence, device.wake, device.power.on, device.power.off, firmware.update. Reset de fábrica somente físico, sem comando remoto.
5. Todo comando é idempotente, de estado desejado, com identificador único, expiração e deduplicação que sobrevive a reconexão e reinicialização. Sucesso somente com confirmação do equipamento; ordem enviada não é ordem cumprida. Estados de resposta: received, processing, success, unverified, failed, timeout, rejected, duplicate.
6. LED RGB da placa é a única luz: azul conectada, verde executado, vermelho erro, roxo processando, piscando lento configuração ou sem rede. Confirme GPIO e ordem de cores na placa real antes de assumir.
7. Quick setup por SoftAP temporário com credencial individual, encerrado após o vínculo. Nenhuma senha de terceiro gravada na Vesta. Nenhuma credencial em log.
8. OTA assinada com partições A/B e rollback; não confirmar imagem antes do teste de saúde. Não ativar eFuses irreversíveis, Secure Boot ou Flash Encryption nesta placa de desenvolvimento.
9. Entregue em etapas pequenas e verificáveis: primeiro conectar e acender o LED certo, depois status, depois descoberta e presença, depois Wake-on-LAN, depois liga/desliga com confirmação, por último OTA. Cada etapa com critério de teste descrito.
10. Ao final de cada etapa, reporte: o que foi feito, arquivos alterados, como testar na placa real, riscos e o que ficou de fora. Push e tag somente com autorização explícita do Ebraim.

Critério de pronto da v0: comando enviado pelo servidor, executado na rede local, confirmação com estado verificado retornando, sem compra nova e sem hardware adicional além de placa e case.

## Observação dele (23/12/2026): limpar a placa antes

A placa já foi usada em outros projetos. Antes de começar, o roteiro inclui limpar a flash por completo e confirmar os 16 MB internos disponíveis, para o projeto nascer sem resíduo de firmware anterior. Registrar no relatório da primeira etapa o comando de limpeza usado e o espaço confirmado.

## Atualização dele (23/12/2026): subir no Git

Ao concluir cada etapa verificável, subir o trabalho para o repositório github.com/enicael/vesta-firmware, com commit descritivo da etapa, para a Mandy ter acesso ao que foi criado e o Codex auditar sobre o código publicado. Push de etapa concluída está autorizado por ele nesta instrução; tag e release continuam dependendo da palavra explícita dele.
