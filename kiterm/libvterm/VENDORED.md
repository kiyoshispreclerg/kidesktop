# libvterm vendorizada

Fonte da libvterm **0.3.3** (MIT, ver `LICENSE`), para o widget
de terminal próprio que vai substituir o VTE 0.28 no kiterm.
Motivo de vendorizar em vez de depender do sistema: distros
antigas trazem libvterm 0.1.x, cuja API é incompatível com a
0.3.x (sem `VTermStringFragment`, `VTermStateFallbacks`,
`VTermSelectionCallbacks`, `attrs.conceal`, `sb_clear`, reflow).
São 9 arquivos `.c`, ~5.800 linhas, 244 KB.

- Origem: `libvterm_0.3.3.orig.tar.gz` do pool do Debian
  (https://deb.debian.org/debian/pool/main/libv/libvterm/)
- sha256 do tarball:
  `09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0`
- Copiado em 2026-12-26. Não editar esta árvore sem documentar
  aqui como patch local (ver abaixo).

## Patch local (2026-12-27): crash de reflow ao encolher

`src/screen.c` (`resize_buffer`) e `src/state.c` (`on_resize`),
marcado com comentários `kiterm local patch`. Motivo: encolher a
janela com linhas wrapped abortava com `screen_resize failed to
update cursor position`, e o contorno no widget (estacionar o
cursor na última linha) não cobria todos os caminhos — linha
lógica começando acima da tela (topo com `continuation=1`, comum
com prompt wrapped em janela bem pequena) fazia a lib inventar um
segmento fantasma acima da tela: largura supercontada, cursor
nunca mapeado e, quando cabia, leitura antes do buffer. Também:
teste de queda pelo topo era `< old_row_end` onde precisava
`<=`; `abort()` virou clamp do cursor; posição final clampada
para dentro da grade; `scrollregion_top/left` clampados no
resize. Rascunho de report para o upstream em
`RELATORIO-resize-reflow.md` (entregáveis da etapa 2).

## Patch local (2026-12-27): texto quebrado no reflow

`src/screen.c` (`resize_buffer`), `src/state.c` (CR/LF em pending
wrap), `src/vterm_internal.h` e `include/vterm.h` (callbacks
novos), marcado com comentários `kiterm local patch`. Motivo: ao
redimensionar, o texto quebrava nos pontos de wrap — a linha
lógica de fronteira perdia todos os segmentos depois do primeiro
(só as linhas até o primeiro segmento iam pro scrollback), o
backfill ao crescer truncava segmentos da largura antiga e
perdia a flag de continuação, segmentos curtos ganhavam uma
linha de brancos inventados no resize seguinte, wide chars
podiam ser partidos entre segmentos, e o prompt do bash se
multiplicava a cada ciclo encolher→crescer (o readline limpa o
layout anterior a partir do cursor, mas o reflow movia o cursor
pra posição lógica nova). Correções: fronteira parcial (cauda
fica na tela, cabeça vai pro scrollback rewrapada), callbacks
opcionais `sb_pushline2`/`sb_popline2` com flag de wrap e
segmento já rewrapado pra largura nova, largura de segmento sem
brancos inventados, breaks sem partir wide char, cursor
preservando offset de segmento+coluna dentro da linha lógica, e
CRLF em pending wrap marcando continuação (CR cancela o pending
wrap). O widget (`kt_term.c`) implementa os callbacks novos,
devolve segmentos de backfill não consumidos ao scrollback e
rewrapa o scrollback inteiro (debounce de 150 ms) após resize.
Rascunho de report para o upstream em `RELATORIO-reflow-texto.md`
(entregáveis da etapa 2).

## Patch local (2026-12-27): prompt repetindo em ciclos de resize

`src/state.c` (CR/LF em pending wrap e após glyph que deu wrap),
`src/screen.c` (`resize_buffer`: shift em vez de clamp do
cursor; tracking de cabeça obsoleta do scrollback),
`src/vterm_internal.h` e `include/vterm.h`
(`vterm_screen_sb_head_stale/dropped`), marcado com comentários
`kiterm local patch`. Motivo: com prompt longo, vários ciclos
diminuir→aumentar repetiam o prompt, inclusive com texto abaixo
do cursor. Três causas: (1) quando a largura iguala o comprimento
do prompt (ou do prompt+input), o readline emite CRLF forçando o
wrap que ele acha que não aconteceu — honrar o CRLF criava uma
linha extra que o modelo de layout dele não conta, e a limpeza do
redraw seguinte errava o primeiro segmento; agora esse LF é
suprimido (o próximo glyph dá wrap naturalmente, ou continua
após o glyph que deu wrap). (2) Ao crescer com o prompt no fundo
de janela baixa, o cursor por offset de segmento caía abaixo da
grade e era clampado, quebrando o invariante que a limpeza do
readline usa; agora o buffer inteiro é shiftado (topo vai pro
scrollback) em vez de clampar. (3) A cabeça do prompt empurrada
pro scrollback em janela bem pequena ficava obsoleta após o
redraw do readline e voltava no backfill ao crescer, uma cópia
por ciclo; a lib agora marca essa cabeça como stale quando a
parte visível é reescrita no lugar (putglyph/erase na linha 0
continuação — output rolando não marca) e o widget descarta a
cabeça stale em vez de backfillar.

## Patch local (2026-12-27): prompt repetindo ao cruzar o wrap

`src/state.c` (CR/LF na última coluna) e `src/vterm_internal.h`,
marcado com comentários `kiterm local patch`; o widget
(`kt_term.c`) ganhou coalescing do `TIOCSWINSZ` (debounce de
50 ms) e drenagem do PTY antes do reflow. Motivo: com prompt
curto, diminuir a janela em passos de mais de uma coluna até o
texto quebrar pra linha de baixo deixava uma cópia do prompt
acima da linha real a cada cruzamento. Causa: quando o resize
pula a largura exata do prompt (ex.: 21→19 cols com prompt de
19), o readline quebra o prompt após `cols-1` caracteres com
CRLF CR — com o cursor na última coluna, mas sem pending wrap,
então os patches anteriores não reconheciam a quebra e ela
virava newline duro. No shrink seguinte a primeira linha
reflowava em duas e a limpeza do readline, que conta as linhas
do layout dele, não alcançava o segmento do topo. Correção:
CRLF com o cursor na última coluna marca tentativamente a linha
nova como continuação da mesma linha lógica; o CR seguinte (o
padrão do readline) confirma, qualquer outro input desmarca —
output normal de `cols-1` caracteres seguido de CRLF continua
sendo newline duro. O coalescing do `TIOCSWINSZ` cobre o outro
caminho: arrasto rápido enfileirava um redraw do prompt por
largura intermediária, e redraw sem etiqueta de largura lido
após resizes seguintes limpa as linhas erradas; agora o filho
só recebe SIGWINCH quando o tamanho assenta (a grade reflow
ao vivo), e o PTY é drenado antes de cada reflow.

## Patch local (2026-12-27): dois estilos de redraw do readline

`src/screen.c` (`resize_buffer`, flag
`cursor_line_start_on_resize` + API
`vterm_screen_set_cursor_line_start_on_resize` em
`include/vterm.h`), marcado com comentários `kiterm local
patch`; o widget (`kt_term.c`) classifica o redraw do filho
após cada `TIOCSWINSZ`. Motivo, provado por log de diagnóstico
de uma máquina real (`KT_DEBUG_RESIZE`): o readline daquela
máquina redesenha o prompt no SIGWINCH com um `CR ESC[K` seco
seguido do prompt, sem cursor-up e sem segundo CR — diferente
do readline clássico, que limpa o layout anterior subindo a
partir do cursor (`CR ESC[K CR ESC[A...`). Os dois estilos
exigem posicionamento de cursor incompatível no reflow: o
clássico quer o offset de segmento preservado; o seco espera o
cursor na primeira linha do prompt, e com offset preservado o
crescer de volta de um prompt wrapped deixava o cursor numa
linha em branco abaixo do prompt colapsado, onde o redraw
escrevia uma segunda cópia — uma por ciclo, 11 prompts no log.
Correção: a lib ganha o modo alternativo (cursor na primeira
linha da linha lógica, só buffer primário) e o widget observa
o primeiro output após cada `TIOCSWINSZ`: assinatura
`CR ESC[K` seguida de CR = clássico, seguida de outra coisa
(OSC/SGR/texto do prompt) = seco; output fora da assinatura
não muda o modelo. Reclassifica a cada winsize, então trocar
de shell reensina. Limitação: no modo seco, resize com o
cursor no fim de uma linha longa de saída (sem newline) põe o
cursor na primeira linha dela; output que continue depois
sobrescreve a partir daí — o modelo de offset também não
preservava esse caso, e sem OSC 133 não há como distinguir
prompt de saída.

Ao atualizar a lib: substituir `include/` e `src/` pelos do
tarball novo, atualizar versão/sha256 acima, **reaplicar os
patches locais se o upstream ainda não tiver corrigido**
(conferir `resize_buffer` em `src/screen.c` e CR/LF em
`src/state.c`) e rodar os testes do kiterm, incluindo encolher
até o mínimo com prompt wrapped e ciclos encolher→crescer com
prompt e saída longa. Updates não chegam via apt; quem notar
versão nova no upstream abre o commit de atualização.
