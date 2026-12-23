# Projeto Vesta — especificação v0.1 (incrementos do parecer)

Data: 22/12/2026. Base: especificação v0 da Mandy + parecer técnico v0
analisado com GPT, trazido pelo Ebraim.
Status: **proposta de incremento para aprovação dele**. Nada aqui muda a
v0 sozinho, e nenhum prompt foi enviado ao Antigravity ou ao Codex.

## 1. A dúvida de arquitetura, resolvida em uma imagem

O desenho original do Ebraim continua valendo: **a Vesta recebe a
comunicação externa e executa na casa**. O que muda é só quem abre a
linha:

```
Você no WhatsApp
      │
      ▼
Muse da pessoa  ──►  Gateway (autoriza: esta pessoa é dona desta Vesta?)
                            │
                            ▼
                      Broker MQTT/TLS  ◄════ linha permanente ════  VESTA
                      (o "correio")        aberta PELA Vesta,      │ executa
                                           de dentro pra fora      ▼
                                                              aparelho da casa
                            ▲                                      │
                            └════ confirmação com estado real ◄════┘
```

- A Vesta, ao ligar, abre uma conexão permanente e criptografada **de
  dentro da casa para fora**, até o broker. É igual ao WhatsApp no
  celular: ninguém abre porta no roteador pra receber mensagem, o
  aparelho mantém a linha aberta e a mensagem desce por ela.
- O comando nasce fora (Muse da pessoa), passa pelo gateway que confere
  dono e permissão, entra no broker e **desce pela linha que a Vesta já
  abriu**. Ela recebe, executa na rede local e devolve a confirmação
  pela mesma linha.
- Portanto o servidor/Docker **não é um cérebro novo** e não substitui o
  desenho dele. Ele é só o correio e o porteiro: guarda a linha aberta
  de cada Vesta, entrega o comando certo pra unidade certa e registra o
  que aconteceu. Quem pensa continua sendo o Muse da pessoa; quem
  executa continua sendo a Vesta.

### Onde esse correio mora

- **Protótipo 1 (casa do Ebraim):** o menor possível — um broker MQTT
  com TLS acessível pela internet (serviço gerenciado ou um Docker
  pequeno num servidor fora de casa) + cadastro simples das unidades.
  Broker dentro de casa não serve pra esse papel, porque o Muse de
  fora não alcança a rede interna — é exatamente o problema que a linha
  aberta pela Vesta resolve.
- **Produto (várias casas):** aí sim a infraestrutura do parecer faz
  sentido — Gateway API, Mosquitto com ACL por aparelho, PostgreSQL
  para vínculo e histórico. Redis e proxy reverso são opcionais, não
  requisito da prova.
- **Pergunta que continua aberta e é a mais importante do produto:**
  como o Muse de cada pessoa publica um comando nesse gateway de forma
  autorizada. O parecer não resolve isso, e a v0.1 também não inventa:
  no protótipo, quem publica somos nós, manualmente/controladamente,
  para provar a cena. A integração oficial com o assistente é decisão
  de plataforma, fase seguinte.

## 2. Veredito sobre o parecer

**É coerente.** Ele confirma o desenho (assistente pensa, Vesta executa,
placa e case e só, sem Home Assistant obrigatório) e aponta limites
reais sem inflar escopo. Os incrementos abaixo são os apontamentos que
viram melhoria de verdade; o resto fica registrado como fase 2 ou
decisão do Ebraim.

## 3. Incrementos aceitos na v0.1

1. **Adaptador local simples, proxy genérico nunca.** Biblioteca externa
   não alcança IP privado da casa sozinha. Na v0, a Vesta executa
   adaptadores locais simples e nomeados (HTTP/MQTT local para
   Tasmota/WLED, Wake-on-LAN, descoberta limitada). Intermediação
   TCP/UDP genérica para qualquer destino fica fora — é porta de abuso.
2. **MQTT sobre TLS com QoS 1, Last Will e ACL por aparelho**, reconexão
   com espera crescente e variação (backoff com jitter). Comando não
   fica retido no broker.
3. **Idempotência de verdade.** QoS 1 pode duplicar entrega, então:
   comando é de **estado desejado** ("luz = ligada", não "alterna"),
   carrega identificador único, expiração (TTL) e deduplicação que
   **sobrevive a reconexão e reinicialização**. Não se promete execução
   exatamente uma vez em falha ambígua.
4. **Sucesso só com confirmação do equipamento.** Estados de resposta
   fechados: `received`, `processing`, `success`, `unverified`,
   `failed`, `timeout`, `rejected`, `duplicate`. Wake-on-LAN enviado
   sem prova de que acordou é `unverified`, nunca `success`. Isso muda
   a resposta padrão do assistente: ela só confirma o que a casa
   confirmou.
5. **Contrato de mensagem tipado.** Versão, `command_id`, identidade da
   Vesta vinculada ao canal autenticado (não só escrita na mensagem),
   comando da lista fechada, alvo cadastrado, parâmetros tipados,
   timeout e expiração. Fora do contrato = `rejected`, sem adivinhação.
6. **Vocabulário em inglês técnico por baixo** (português na conversa):
   `system.status`, `device.discover`, `device.presence`,
   `device.wake`, `device.power.on`, `device.power.off`,
   `firmware.update`. Reset de fábrica **só físico**, sem comando
   remoto.
7. **Base de firmware enxuta e oficial:** ESP-IDF/FreeRTOS, ESP-MQTT +
   mbedTLS, cJSON/NVS, mDNS/SSDP limitado, HTTPS OTA assinada com
   partições A/B e rollback sem confirmar imagem antes do teste de
   saúde, SoftAP temporário de configuração com credencial individual
   e encerramento após o vínculo. Versões fixadas na implementação.
8. **Identidade por unidade:** credencial única por Vesta, código
   temporário de associação, revogação e isolamento por proprietário.
   Reset físico apaga o vínculo local e exige novo cadastro, com
   revogação da identidade anterior no serviço.
9. **Confirmação de ação sensível vinculada** à ação, ao alvo e a um
   prazo — um "sim" genérico não autoriza outra coisa depois.
10. **Limites físicos declarados:** ESP32-S3 é Wi-Fi 2,4 GHz; aparelho
    em 5 GHz só é alcançável se o roteador permitir conversa entre as
    redes; isolamento de clientes e VLAN podem impedir descoberta e
    controle, e isso é reportado, não escondido. Bluetooth Classic de
    áudio não existe no S3; Zigbee/Thread/IR fora sem hardware extra.

## 4. O que NÃO entra agora (registrado, não esquecido)

- **eFuses (Secure Boot, Flash Encryption, NVS Encryption):** parte é
  irreversível. Não ativar na única placa de desenvolvimento sem
  procedimento de recuperação e autorização explícita do Ebraim.
  Planejar para produção, não para o protótipo.
- **Infraestrutura completa** (PostgreSQL, Redis, proxy): destino do
  produto, peso desnecessário na prova de uma unidade.
- **Integrações pesadas** (PyChromecast, androidtvremote2, Chiaki,
  SamsungTVWS, PyWebOSTV, TinyTuya, SoCo, adb-shell): continuam fora da
  placa e fora da v0; cada uma entra como módulo próprio, com o limite
  de acesso à rede local resolvido caso a caso.
- **BLE (NimBLE):** evolução posterior, não requisito da cena.

## 5. Decisão que continua do Ebraim

**Primeira demonstração:** o parecer recomenda luz ou tomada
Tasmota/WLED (prova técnica mais confiável, com leitura de estado após
a ação) e Xbox depois. A recomendação anterior da Mandy era acordar o
Xbox (cena mais vendável, aparelho que ele já tem, sem compra nova).
Leitura combinada: **prova técnica com luz/tomada se houver uma na
ponta; cena de venda com Xbox logo em seguida.** Se não houver
luz/tomada disponível sem compra, o Xbox continua sendo a cena da v0,
com a resposta honesta de `unverified` até confirmar que acordou.
Quem decide é ele.

As outras três recomendações (MQTT/TLS, descoberta assistida com
confirmação, inglês no protocolo) o parecer confirma; seguem aguardando
o "aprovo" dele para fechar a especificação.

## 6. Critério de pronto (v0.1, reforçado)

Ele, do sofá, manda o comando pelo WhatsApp; a Vesta recebe pela linha
que ela mesma abriu; a casa responde; a confirmação volta **com estado
verificado**; tudo em vídeo curto sem edição, sem compra nova e sem
hardware adicional. Testes mínimos da homologação: reconexão após queda
de Wi-Fi e de broker; comando de outro dono recusado; duplicata sem
repetição e ordem expirada recusada; OTA com falha voltando à versão
anterior; reset físico apagando vínculo; configuração por leigo.

## 7. Próximo passo se ele aprovar

1. Fechar a v0.1 como contrato (este documento + especificação v0).
2. Atualizar os prompts do Antigravity (implementação) e do Codex
   (auditoria) com os incrementos 1–10 — sem reescrever o que já estava
   certo.
3. Só então código. Push, tag e aprovação de ferramenta continuam só
   com a palavra explícita dele.
