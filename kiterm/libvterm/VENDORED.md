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

Ao atualizar a lib: substituir `include/` e `src/` pelos do
tarball novo, atualizar versão/sha256 acima, **reaplicar os
patches locais se o upstream ainda não tiver corrigido**
(conferir `resize_buffer` em `src/screen.c` e CR/LF em
`src/state.c`) e rodar os testes do kiterm, incluindo encolher
até o mínimo com prompt wrapped e ciclos encolher→crescer com
prompt e saída longa. Updates não chegam via apt; quem notar
versão nova no upstream abre o commit de atualização.
