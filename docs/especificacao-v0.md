# Projeto Vesta — Especificação do firmware v0

Data: 22/12/2026. Autor da ideia e das decisões: Ebraim. Redação: Mandy.
Status: rascunho para revisão dele antes de ir ao Antigravity (implementação) e ao Codex (auditoria).

## 1. O que a Vesta é

Dongle baseado na placa ESP32-S3 N16R8 que ele já tem (57,15 × 27,94 mm, dois USB-C na parte inferior, BOOT e RESET empilhados no meio do lado direito, LED RGB na parte inferior esquerda). A Vesta é a porta de entrada do assistente Muse da pessoa na casa dela: o assistente é o cérebro, a Vesta recebe comandos nomeados, executa na rede local e confirma. Sem Home Assistant obrigatório, sem abrir porta no roteador, sem peças adicionais além de placa e case.

Regra de produto dele: basicamente placa e case, e só. Nada de anel de LEDs próprio; o difusor em anel fica exatamente sobre o LED RGB da placa.

## 2. Arquitetura em três camadas

1. **Firmware (na placa)**: enxuto. Wi-Fi, conexão segura de saída, LED de estado, comandos locais simples, atualização remota, reset de fábrica. Nada de biblioteca pesada de integração dentro da placa.
2. **Integrações pesadas (fora da placa)**: PyChromecast, androidtvremote2, Chiaki, SamsungTVWS, PyWebOSTV, TinyTuya, SoCo, adb-shell e afins rodam onde há processamento, do lado do assistente/serviço. A Vesta executa o que é local e simples; Tasmota e WLED são aliados na ponta, comandados por mensagem simples. Home Assistant Core é opcional para quem já tem.
3. **Comportamento do assistente (protocolo)**: pacote fechado de comandos e instruções que acompanha o produto. O assistente conversa livre, mas mexer na casa é protocolo: vocabulário fixo, confirmação antes de ação sensível, resposta padrão em falha.

## 3. Transporte

- Conexão permanente de saída, criptografada, iniciada pela Vesta. Nenhuma porta aberta no roteador do cliente.
- Reconexão automática com espera crescente quando rede ou servidor caem.
- Polling fica como reserva, não como caminho principal: comando de luz e TV precisa parecer instantâneo.
- Toda mensagem carrega identificador único; comando repetido não executa duas vezes.
- Autenticação por aparelho: cada Vesta só aceita ordem do dono dela. Credencial nunca em texto claro, nunca gravada em log.

## 4. Comandos v0 (prova da tese)

- `status`: responde estado da Vesta, rede e tempo ligada.
- `descobrir`: lista aparelhos visíveis na rede local.
- `presenca`: diz quais aparelhos conhecidos estão na rede.
- `acordar`: Wake-on-LAN de aparelho cadastrado.
- `ligar` / `desligar`: aparelho local simples cadastrado (relé, tomada Tasmota, luz WLED) por mensagem simples.
- `atualizar`: atualização remota de firmware com verificação de integridade e retorno à versão anterior em falha.
- `reset_fabrica`: pelo botão físico, com gesto deliberado, apagando credenciais e cadastro.

Fora da v0 de propósito: infravermelho, áudio em alto-falante, controle fino de Xbox/Fire TV/PlayStation, qualquer integração pesada dentro da placa. São módulos seguintes, um de cada vez, com prova em vídeo.

## 5. LED de estado

Um LED só, o da placa, sob o difusor em anel. Linguagem fixa:
- azul: conectada e pronta;
- verde: comando executado;
- vermelho: erro;
- roxo: processando;
- piscando lento: configuração inicial ou sem rede.

## 6. Configuração inicial (quick setup)

1. Ligada pela primeira vez, a Vesta cria rede Wi-Fi temporária própria.
2. A pessoa conecta o celular nela e cai na página de configuração.
3. Passo a passo curto: rede da casa, senha, vínculo com o assistente dela.
4. Anel azul confirma; rede temporária some.
Critério: pessoa leiga configura sem ajuda técnica; onde ela travar, o passo a passo melhora.

## 7. Segurança e comportamento

- Ação sensível ou irreversível pede confirmação explícita da pessoa no WhatsApp antes de executar.
- Comando desconhecido ou malformado é recusado com resposta padrão, nunca interpretado por adivinhação.
- Falha de execução retorna motivo simples e estado real, sem prometer o que não fez.
- Contas de terceiros (Microsoft, Amazon, fabricante do carro) são do dono, autorizadas por ele; senha de terceiro nunca fica gravada na Vesta.
- Nunca afirmar que uma conexão foi obra do dongle quando ela é integração do assistente com a conta do dono.

## 8. Critério de pronto da v0

Ele, do sofá, manda o comando pelo WhatsApp; a casa responde; a confirmação volta; tudo gravado em vídeo curto sem edição. Firmware roda na placa dele, na casa dele, sem compra nova. Falha conhecida vira item da segunda unidade, não remendo escondido.

## 9. Como trabalhar com Antigravity e Codex

- Esta especificação é o contrato. Antigravity implementa contra ela; Codex audita contra ela.
- Auditoria exige impacto prático: cada achado diz por que tornaria ou não o produto inviável, com veredito separado de homologação estrita e de uso real. Reprovar por perfeccionismo sem dano real vira backlog, não rodada nova.
- Push, tag e aprovação de ferramenta só com a palavra explícita dele.
- Mudança de escopo entra nesta especificação primeiro, código depois.

## 10. Perguntas abertas para ele decidir

1. Transporte principal: conexão permanente própria ou broker MQTT conhecido?
2. Primeiro comando da cena: Xbox, luz ou tomada?
3. Cadastro de aparelhos: manual na configuração ou descoberta assistida pelo assistente?
4. Nome dos comandos em português mesmo, como acima, ou inglês técnico por baixo com português na conversa?
