# Projeto Vesta — Prompt de auditoria v0 para o Codex

Copiar e colar no Codex quando a primeira etapa do Antigravity estiver publicada em github.com/enicael/vesta-firmware, junto da especificação v0 e dos incrementos v0.1.

---

Você vai auditar o firmware v0 do Projeto Vesta publicado em github.com/enicael/vesta-firmware, contra a especificação anexa, que é o contrato.

Regras da auditoria:
1. Para cada achado, declare o impacto prático: por que ele tornaria ou não o produto inviável em uso real. Achado sem dano real demonstrado vira backlog, não reprovação.
2. Veredito separado em dois níveis: homologação estrita e uso real no protótipo. Reprovar por perfeccionismo sem dano é secar gelo.
3. Confira especialmente: conexão de saída sem porta aberta, autenticação individual por aparelho, comandos fechados e tipados, idempotência com expiração e deduplicação que sobrevive a reinicialização, sucesso somente com confirmação do equipamento, nenhuma credencial em log, nenhum proxy genérico para a rede local, reset de fábrica somente físico, OTA assinada com rollback, nenhum eFuse irreversível ativado.
4. Valide o histórico antes de rotular defeito: leia os commits e a especificação antes de concluir que algo está errado.
5. Não altere código, não faça push, não crie tag. Auditoria é leitura e parecer.
6. Entregue: resumo do que foi auditado com o commit exato, achados com impacto prático, backlog separado, e os dois vereditos.
