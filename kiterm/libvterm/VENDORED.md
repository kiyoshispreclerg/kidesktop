# libvterm vendorizada

Fonte não modificada da libvterm **0.3.3** (MIT, ver `LICENSE`),
para o widget de terminal próprio que vai substituir o VTE 0.28
no kiterm. Motivo de vendorizar em vez de depender do sistema:
distros antigas trazem libvterm 0.1.x, cuja API é incompatível
com a 0.3.x (sem `VTermStringFragment`, `VTermStateFallbacks`,
`VTermSelectionCallbacks`, `attrs.conceal`, `sb_clear`, reflow).
São 9 arquivos `.c`, ~5.800 linhas, 244 KB.

- Origem: `libvterm_0.3.3.orig.tar.gz` do pool do Debian
  (https://deb.debian.org/debian/pool/main/libv/libvterm/)
- sha256 do tarball:
  `09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0`
- Copiado em 2026-12-26, sem alterações locais. Não editar esta
  árvore: correções vão para o upstream ou, se inevitáveis, ficam
  documentadas aqui como patch local.
- Atualização (inclusive de segurança): substituir `include/` e
  `src/` pelos do tarball novo, atualizar versão/sha256 acima e
  rodar os testes do kiterm. Updates não chegam via apt; quem
  notar versão nova no upstream abre o commit de atualização.
