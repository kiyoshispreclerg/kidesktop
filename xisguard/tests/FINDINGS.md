# Achados da matriz de testes

Registro dos problemas que `matrix.py` encontrou, para acompanhar a correção de
cada um. Edite este arquivo à mão: status, data e notas. Depois de cada
correção, rode a matriz de novo e anote o resultado na seção do achado.

Status possíveis: `aberto` · `em andamento` · `corrigido` · `não é bug`
(decisão de projeto: ajustar `Model.expect`) · `quebrou` (a correção causou
regressão: descreva).

## Histórico de rodadas

| data | commit | resposta | passaram | relatório | notas |
|---|---|---|---|---|---|
| 2026-10-25 | f5fad50 + kit não commitado | deny | 40/84 | `/tmp/xisguard-matrix/20261025-primeira-rodada/report.md` | primeira rodada; 7 de 9216 células variaram entre execuções (achado 6) |
| 2026-10-25 | f5fad50 + kit não commitado | deny | 40/84 + 18/25 cenários | `/tmp/xisguard-matrix/20261025-cenarios/report.md` | suíte de cenários adicionada (achados 7–10); matriz idêntica à rodada anterior |
| 2026-10-28 | 05a5743 + xnotify.c não commitado | deny | 84/84 + 25/25 cenários | `/tmp/xisguard-matrix/20261028-181528/report.md` | servidor com achados 11/12 corrigidos; `realsession.py` 96/96 (servidor instalado antigo: 46/96) |

Para registrar uma nova rodada: `make -C xisguard matrix MATRIX_ARGS="-j 12"` e
uma linha acima. O relatório fica em `--out`, copie-o se quiser guardar.

## Resumo

| # | achado | onde | status |
|---|---|---|---|
| 1 | Perder as regras de sistema deixa o servidor em modo legado até reiniciar o X | servidor (Xnotify) | corrigido |
| 2 | Desligar o modo permissivo apaga as regras de usuário no servidor | xisguard | em andamento |
| 3 | Modo seguro e `REMOVE_RULE` não retiram acesso; desligar o seguro não reativa regras | xisguard | corrigido |
| 4 | Regras de sistema adicionadas em runtime só valem após reiniciar o X, se a sessão abriu sem nenhuma | servidor | corrigido |
| 5 | Janela de ~5 s negando tudo ao remover as regras de sistema | servidor | aberto (talvez aceitável) |
| 6 | O primeiro pedido depois que o guard reinicia se perde | servidor ou xisguard | aberto |
| 7 | `--deny` (inclusive `--deny ALL`) não vence as regras de usuário | xisguard | corrigido |
| 8 | `--allow` nega a primeira tentativa, e só concede para aqueles argumentos exatos | xisguard (+ servidor) | corrigido |
| 9 | Regras EXACT (`exe\|args`) do `perms.conf` se perdem ao reiniciar o guard | xisguard | corrigido |
| 10 | "Deny" permanente no modo seguro continua perguntando toda vez | xisguard | corrigido |
| 11 | `ALLOW ALL <guard>` no perms.conf rebaixa o guard: o servidor passa a recusá-lo | servidor | corrigido |
| 12 | Sem regras de sistema o guard não recebe REPORTs; mensagem recusada conta como heartbeat | servidor | corrigido |
| 13 | `perms.conf` com mais de 200 regras: as demais nunca chegam ao servidor e o Trust anexa cópias para sempre | xisguard | em andamento |

---

## 1. Perder as regras de sistema deixa o servidor em modo legado até reiniciar o X

**Sintoma:** com o guard rodando, se `xnotify.conf*` some (ou fica vazio), o
servidor passa a permitir tudo. Quando os arquivos voltam e o guard manda
`RELOAD`, nada muda: o servidor continua permitindo tudo.

**Causa (lida no código, ainda não confirmada com correção):**
`XnotifyLoadConfig()` desliga `security_mode` quando não carrega nenhuma regra.
`is_trusted_sender()` retorna `FALSE` sempre que `security_mode` está desligado,
então o servidor passa a ignorar todos os comandos do guard, inclusive o
`RELOAD` que o faria sair do modo legado. Ver `Xext/xnotify/xnotify.c`.

**Gravidade:** a maior. É uma perda total de proteção, sem aviso, até reiniciar
o X.

**Reproduzir:**
```sh
python3 xisguard/tests/matrix.py -k '^sys-rules_usr-0_guard-1_perm-0_sec-0_unk-ask$'
```
Rodadas `sys=none` e as seguintes: todas `ALLOW`. Passos `sys=base (back)` e
`sys=rules (back)` deveriam voltar a negar.

**Direções possíveis (decidir):**
- manter `security_mode` ligado enquanto o guard estiver vivo, mesmo sem regras
  de sistema;
- aceitar comandos do guard em modo legado se vierem de um executável já
  autenticado no início da sessão;
- documentar como limitação e fazer o xisguard avisar quando o servidor entrar
  em modo legado (ele já recebe `STATUS`).

**Status:** corrigido

**Notas / histórico:**
- 2026-10-28: decidido que servidor sem regras de sistema fica permissivo
  (é o comportamento desejado, não perda de proteção). O que estava errado era
  não conseguir sair dele: em modo legado o servidor agora aceita do mesmo uid
  heartbeat, `STATUS`, `GET_CONFIG_PATH` e `RELOAD` (nunca regras), então
  restaurar os arquivos + `RELOAD` volta a aplicar as regras.
  `realsession.py` cenário `rules_removed_at_runtime` passa.

---

## 2. Desligar o modo permissivo apaga as regras de usuário no servidor

**Sintoma:** com `usr=1` (regras em `perms.conf`), ligar e depois desligar o
permissivo (`SET_PERMISSIVE`) faz o programa com regra de usuário passar a ser
negado. Nos testes: o primeiro uso depois do desligamento é negado (e perguntado,
ou morto, conforme o modo).

**Causa (lida no código):** desligar manda `{"command":"RELOAD"}` ao servidor,
que apaga a tabela de regras inteira, incluindo as regras de usuário enviadas
pelo guard. O `SET_PERMISSIVE` não chama `send_all_permissions_to_xserver()`
depois. Compare com `request_server_reload()` (`xisguard.c`, ~1388), que só
reaplica o permissivo, também sem reenviar as regras.

**Reproduzir:**
```sh
python3 xisguard/tests/matrix.py -k 'usr-1_guard-1_perm-0_sec-0'
```
Passos `permissive=0` e `permissive=0 (back)`, coluna `user:*`.

**Correção provável:** depois do `RELOAD` em `SET_PERMISSIVE` (desligar), e
também em `request_server_reload()`, chamar `send_all_permissions_to_xserver()`.

**Status:** em andamento

**Notas / histórico:**
- 2026-10-26: corrigido no xisguard.c (matriz 40→48/84 ao corrigir); falta testar na sessão real.
- 2026-10-28: `realsession.py` (Xephyr + xisguard/xisserve reais): ligar e desligar o permissivo duas vezes mantém as regras de usuário.

---

## 3. Modo seguro e `REMOVE_RULE` não retiram acesso; desligar o seguro não reativa regras

**Sintoma (três formas do mesmo problema):**
- `SET_STATUS secure_mode=1` esvazia as regras de usuário no guard, mas o
  servidor continua com as que já recebeu: o programa de usuário continua
  `ALLOW`.
- `REMOVE_RULE` de uma regra de usuário não tira o acesso (a limitação já está
  documentada em XISGUARD.md, mas vale também para programas que ainda vão
  abrir, não só para clientes já conectados).
- `SET_STATUS secure_mode=0` recarrega `perms.conf` no guard, mas não reenvia as
  regras ao servidor.

**Causa:** nenhum desses caminhos faz `RELOAD` + `send_all_permissions_to_xserver()`.
O `SET_STATUS` só chama `load_user_config()`.

**Decisão de projeto pendente:** o esperado é que o acesso siga a regra
atual? A matriz assume que sim (`Model.expect`). Se a decisão for outra
(mantém até a sessão acabar), mude o `Model` e marque `não é bug`.

**Reproduzir:** passos `secure=1`, `secure=0 (back)`, `usr=0`, `usr=0 (back)`,
coluna `user:*`.

**Status:** corrigido

**Notas / histórico:**
- 2026-10-27: decidido que o acesso segue a regra atual. `SET_STATUS secure_mode` e `REMOVE_RULE` agora fazem RELOAD + reenvio das regras; o kiconf avisa antes (zera autorizações, pode fechar programas). Falta testar na sessão real.

---

## 4. Regras de sistema adicionadas em runtime só valem após reiniciar o X, se a sessão abriu sem nenhuma

**Sintoma:** sessão que abre com `sys=none` (modo legado). Mesmo escrevendo as
regras e mandando `RELOAD` pelo guard, o servidor continua permitindo tudo.

**Causa:** mesma do achado 1 (guard não autenticado em modo legado).

**Nota:** provavelmente se resolve junto com o 1. Se a decisão do 1 for "é
limitação", o README deve dizer que, sem nenhum arquivo de regras de sistema no
início, o xisguard não protege nada.

**Status:** corrigido

**Notas / histórico:**
- 2026-10-28: corrigido junto com o 1 (`RELOAD` aceito em modo legado).
  `realsession.py` cenário `no_rules`, passo "rules added at runtime".

---

## 5. Janela de ~5 s negando tudo ao remover as regras de sistema

**Sintoma:** ao ir de `sys=rules/base` para `sys=none` com o guard rodando, o
servidor primeiro nega tudo (e pergunta) por ~5 s, e só depois entra em modo
legado.

**Causa:** o servidor recarrega as regras, não acha nenhuma, e desliga o
`security_mode`; mas considera o guard vivo até o heartbeat expirar (5 s) e só
então reconfigura. O guard recusa/ignora o estado intermediário.

**Impacto:** baixo isoladamente; relevante junto com o achado 1.

**Nota sobre o kit:** `matrix.py` espera 6,5 s depois de mudar regras de
sistema para não depender dessa janela. Se o achado 1 for corrigido, vale
reduzir ou remover essa espera e testar a janela de propósito.

**Status:** aberto (talvez aceitável)

**Notas / histórico:**
-

---

## 6. O primeiro pedido depois que o guard reinicia se perde

**Sintoma:** com `guard=0` e depois `guard=1` (guard reiniciado), o primeiro
programa sem regra a pedir permissão é negado sem diálogo e sem ser
perguntado. É intermitente: na repetição de uma mesma configuração, o programa
afetado muda (`sys:SCREEN` numa rodada, `sys:SELECTION` na outra, e
`KILLED`/`DENY` trocam). Foi a única fonte de variação entre execuções
(7 de 9216 células).

**Causa (hipótese, não confirmada):** o `notify_sock` do servidor continua
conectado ao arquivo de socket antigo do guard (que foi apagado no
desligamento). O primeiro `send()` falha, o servidor fecha o socket e descarta a
mensagem; a seguinte, depois de reabrir, funciona.

**Como confirmar:** olhar `xserver.log` e `guard.log` da configuração
`sys-base_usr-0_guard-1_perm-0_sec-0_unk-ask` em torno de `guard=1 (back)`.

**Reproduzir de forma determinística:** cenário `guard_restart_first_request`
(`python3 xisguard/tests/matrix.py --suite scenarios -k restart_first`). Os
outros cenários contornam este bug com um probe descartável depois de cada
restart do guard (`absorb_first_request` em `scenarios.py`). Quando ele for
corrigido, dá para remover esse contorno.

**Correção provável:** no servidor, em `Xnotify()`/`XnotifyReport()`, quando o
`send()` falha com `ECONNREFUSED`/`ENOENT`, reabrir o socket e tentar de novo
uma vez antes de descartar. Hoje só fecha e retorna.

**Status:** aberto

**Notas / histórico:**
-

---

## 7. `--deny` (inclusive `--deny ALL`) não vence as regras de usuário

**Sintoma:** `xisguard --deny SCREEN` com `ALLOW SCREEN <prog>` no
`perms.conf`: o programa continua conseguindo SCREEN. O README diz que os
overrides da linha de comando "take priority over perms.conf rules". O mesmo
acontece com `--deny ALL`.

**Causa (confirmada no `guard.log`):** o override só é consultado em
`handle_message()`, ou seja, quando o servidor pergunta. Mas na inicialização
`send_all_permissions_to_xserver()` já mandou as regras de usuário como
`ALLOW` ao servidor, que concede direto, sem perguntar ao guard.

**Correção provável:** em `send_all_permissions_to_xserver()`, não enviar
`ALLOW` para ações em `cli_deny_mask`; ou mandar `DENY_ACTION` para elas depois
da sincronização. Decidir também se `--deny` deve valer contra regras de
sistema: a suíte assume que não (`cli_deny`, primeira verificação).

**Reproduzir:** cenários `cli_deny` e `cli_deny_all`.

**Status:** corrigido

**Notas / histórico:**
- 2026-10-26: corrigido no xisguard.c (cenários cli_deny/cli_deny_all passam); falta testar na sessão real.

---

## 8. `--allow` nega a primeira tentativa, e só concede para aqueles argumentos exatos

**Sintoma:** com `xisguard --allow SCREEN`, um programa sem regra tem a
primeira captura negada. O README diz que o guard "respond immediately".
Pelo `guard.log`, o guard concede para `exe|args`, ou seja, só para aquela
linha de comando exata. O mesmo programa aberto com outros argumentos é negado
de novo na primeira tentativa.

**Causa:** o servidor nega antes de perguntar (`XnotifyIsAllowed` devolve
`FALSE` e notifica o guard). A resposta `ALLOW` do override chega depois e só
vale para tentativas seguintes. E `handle_message()` monta a chave com os
argumentos (`exe|args`), que é o que o override envia.

**Correção provável:** na inicialização (e depois de cada `RELOAD`/sincronização),
mandar `ALLOW_ACTION` para cada ação em `cli_allow_mask`, como o modo
permissivo faz com todas (`permissive_reapply()`). Assim o servidor nem
pergunta.

**Reproduzir:** cenário `cli_allow`.

**Status:** corrigido

**Notas / histórico:**
- 2026-10-26: corrigido no xisguard.c (cenário cli_allow passa); falta testar na sessão real.

---

## 9. Regras EXACT (`exe|args`) do `perms.conf` se perdem ao reiniciar o guard

**Sintoma:** responder "Allow EXACT" ou "Trust EXACT" no modo normal funciona
na sessão. Depois que o guard reinicia (ou no próximo login), o programa volta
a ser perguntado.

**Causa (confirmada no `guard.log`):** a regra é gravada inteira
(`ALLOW SCREEN /prog|--hold-ms 1200`), mas `load_user_config()` separa os
campos com `strtok` por espaço. O padrão vira `/prog|--hold-ms`, e é isso que
vai ao servidor (`Sent: ALLOW SCREEN for /prog|--hold-ms`). Quase toda linha
de comando real tem espaços nos argumentos.

No modo seguro funciona: o parser do servidor lida com os espaços.

**Correção provável:** em `load_user_config()`, o padrão é o resto da linha
depois da ação (não o próximo token). Ver como `XnotifyLoadFile()` do servidor
faz e usar a mesma regra. Conferir também `REMOVE_RULE`/`LIST_RULES`, que
comparam o padrão.

**Reproduzir:** cenários `answer-allow_exact-normal` e
`answer-trust_exact-normal`, verificação "after a guard restart".

**Status:** corrigido

**Notas / histórico:**
- 2026-10-26: corrigido no xisguard.c (cenários *_exact-normal passam); falta testar na sessão real.

---

## 10. "Deny" permanente no modo seguro continua perguntando toda vez

**Sintoma:** no modo seguro, responder "Deny" grava `DENY SCREEN <prog>` nas
regras de sistema via pkexec, corretamente. Mas toda vez que o programa tenta
de novo, o diálogo aparece outra vez. No modo normal a regra é respeitada sem
perguntar.

**Causa:** o servidor nega pela regra, mas regra de `DENY` não impede que ele
notifique o guard (`XnotifyIsAllowed` notifica sempre que não concede). No modo
normal o guard acha o `DENY` no `perms.conf` e responde sem diálogo. No modo
seguro o guard não carrega regra nenhuma em memória, então trata como programa
desconhecido.

**Correção provável (escolher):**
- servidor: não notificar o guard quando existe uma regra `DENY` explícita para
  o exe/ação (só notificar quando não há regra);
- guard: no modo seguro, carregar também as regras de sistema (o diretório vem
  de `GET_CONFIG_PATH`) só para consulta.

**Reproduzir:** cenário `answer-deny-secure`.

**Status:** corrigido

**Notas / histórico:**
- 2026-10-26: corrigido no xisguard.c (cenário answer-deny-secure passa); falta testar na sessão real.

---

## 11. `ALLOW ALL <guard>` no perms.conf rebaixa o guard

**Sintoma:** na sessão real com regras de sistema, o xisguard para de
perguntar e as regras de usuário deixam de valer. O log do X enche de
`Xnotify: rejecting message - /usr/local/bin/xisguard is not an authorized guard`.

**Causa:** `XnotifyAllowAll()` fazia `perm_mask = XNOTIFY_ALL_ACTIONS_MASK`
(bits 1–16), apagando o bit 17 (`XNOTIFY_GUARD`) que veio do
`ALLOW XNOTIFY <guard>` do sistema. Quem já respondeu "Confiar" para o
próprio xisguard tem `ALLOW ALL /usr/local/bin/xisguard` no perms.conf, e o
sync inicial rebaixava o guard. Daí em diante tudo o que ele mandava era
recusado, inclusive o resto das regras de usuário. `XnotifyDenyAll()` tinha o
mesmo problema.

**Correção:** `ALLOW ALL`/`DENY ALL` só mexem nos bits de ação; o bit de
guard só vem das regras de sistema.

**Reproduzir:** `realsession.py` contra o servidor antigo: 50/96 falham,
"guard never rejected" com centenas de recusas.

**Status:** corrigido (servidor, 2026-10-28)

---

## 12. Sem regras de sistema o guard não recebe REPORTs; mensagem recusada conta como heartbeat

**Sintoma:** servidor sem regras (permissivo): o xisguard não recebe nenhum
`REPORT`, então o painel/notificações não mostram nada. E, com regras, uma
rodada de mensagens toda recusada ainda mantinha o guard "vivo".

**Causa:** em modo legado `XnotifyIsAllowed()` retornava antes de
`XnotifyReport()`, e o guard nunca ficava vivo (`is_trusted_sender()` recusava
tudo). `XnotifyPoll()` chamava `XnotifyGuardHeartbeat(0)` no fim
incondicionalmente.

**Correção:** em modo legado o servidor permite tudo e manda `REPORT` ao guard
vivo (heartbeat do mesmo uid aceito, comandos de regra ignorados). O heartbeat
do fim do poll só conta se alguma mensagem confiável chegou.

**Status:** corrigido (servidor, 2026-10-28)

---

## 13. `perms.conf` com mais de 200 regras nunca sincroniza inteiro

**Sintoma:** com ~500 linhas no `perms.conf`, a cada login os programas
precisam ser aprovados de novo. O botão Confiar grava `ALLOW ALL` no arquivo
e vale na sessão, mas no próximo login pergunta outra vez — e grava outra
cópia da mesma linha, fazendo o arquivo crescer sem parar.

**Causa:** `load_user_config()` parava em `MAX_IGNORED` (200) regras: só as
200 primeiras entravam na memória e iam ao servidor no `send_all_permissions_to_xserver()`
da subida. Regra nova é anexada no fim do arquivo, ou seja, já nasce além do
teto. Para piorar, a deduplicação do `save_rule()` comparava a ação gravada
(`""` para ALL) com `"ALL"`, nunca casava, e nem comparava ALLOW/DENY — cada
Confiar anexava uma cópia. E `REMOVE_RULE`/`REVOKE_ACCESS` reescrevem o
arquivo a partir da memória, truncando-o nas 200 regras carregadas.

O servidor (XiS) não tem teto de regras: lista/hash dinâmicos em
`Xext/xnotify/xnotify.c`, e o socket datagram Unix bloqueia o remetente
quando a fila enche, então a rajada da sincronização não perde datagramas.

**Correção:** array de regras dinâmico (sem teto), duplicatas exatas puladas
na carga e deduplicação do `save_rule()` corrigida (ALL e ALLOW/DENY).
`MAX_IGNORED` fica só para o `ignore.conf`.

**Status:** em andamento

**Notas / histórico:**
- 2026-12-26: reproduzido com servidor falso e `perms.conf` de 500 linhas
  (450 únicas + 50 duplicatas): antes, 200 `ALLOW_ALL` enviados, regra da
  linha 450 ausente, Confiar repetido anexando cópias e `REMOVE_RULE`
  truncando o arquivo para 199 linhas; depois, as 450 únicas enviadas,
  duplicatas ignoradas e nenhuma cópia nova ao salvar regra existente.
  Falta testar na sessão real.
- 2026-12-26: o guard ficou bom na sessão real. A pedido, o kiconf ganhou o
  botão "Remover duplicados" na aba de regras de usuário: o `LIST_RULES`
  passou a reportar `duplicates` e o comando novo `REMOVE_DUPLICATES`
  reescreve o `perms.conf` sem as linhas duplicadas (primeira ocorrência e
  comentários/linhas estranhas preservados, backup pelo safefile), com
  confirmação mostrando a contagem. A tabela do kiconf também parava em 256
  regras (`MAX_XG_RULES`), agora 1024 (o teto real passa a ser a resposta de
  64 KB do socket de controle).

---

## O que os cenários confirmaram que funciona

Serve de base para pegar regressões: se algum destes passar a falhar, é algo
novo.

- `no_pause`: pausa (SIGSTOP) só quando desligado; vale no início, em
  runtime e de volta, e é persistido.
- `ignore.conf` nunca concede permissão; `LIST/ADD/REMOVE_IGNORED` e a flag
  `ignored` do `LIST_ACTIVE` funcionam.
- `notify_actions` filtra `LIST_ACTIVE` e não desliga o diálogo; persistido.
- `--allow X --deny X`: deny vence. Overrides não são salvos e somem ao
  reiniciar sem eles.
- `SET_PERMISSIVE` com e sem `persist`: `GET_STATUS`, `xnotify.conf` e o
  estado depois de reiniciar estão corretos.
- Respostas Allow, Trust e Deny (normal), Allow, Trust e EXACT (seguro), e as
  de sessão: gravam no lugar certo, valem para o mesmo programa, Trust cobre
  outras ações, as de sessão não sobrevivem ao restart.
- Polkit cancelado no modo seguro: vale só para a sessão, nada é gravado.

## Não cobertos (ainda)

Ver "O que não está coberto" no README. Os achados acima são só do que a
matriz e os cenários exercitam hoje.
