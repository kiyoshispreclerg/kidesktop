**[English](building.md)** · **Português (Brasil)**

# Compilando o KiDesktop

[← Voltar ao README](../README.pt-BR.md)

## Pacotes: core e base

O KiDesktop é distribuído em dois grupos, compilados e empacotados à parte:

- **core** -- o desktop em si (sessão e janelas, shell, configurações,
  histórico e área de transferência e as peças específicas do XiS). Pacote
  `kidesktop-core`.
- **base** -- os aplicativos do dia a dia. Pacote
  `kidesktop-base`, que depende do core. Bibliotecas pesadas são apenas
  recomendadas: cada app roda sem elas, com as funções correspondentes
  desativadas.

O `kidesktop-core` também substitui o antigo pacote único `kidesktop`.
`apt install ./kidesktop-core_*.deb ./kidesktop-base_*.deb` instala os dois.

## Compilação

Para a suíte completa (core + base), a partir da raiz do repositório:

```sh
./configure   # verifica as dependências compartilhadas (cairo, pango, imlib2, dbus-1, gtk2)
make install
```

O `./configure` também escolhe o que um `make` simples compila e guarda isso
em `config.mk`:

```sh
./configure --core-only   # só o desktop: sem kiterm, kifiles, ...
./configure --with-base   # core + base (o padrão)
```

Cada grupo também pode ser compilado ou instalado sozinho, seja qual for a
escolha do `./configure`: `make core`, `make base`, `make install-core`,
`make install-base`, `make install-kim` (as ações de arquivo dos extras;
um `make install` comum inclui elas junto do base). Apps do base que
ainda não têm código são ignorados.

Cada componente também compila sozinho, pulando o `./configure`:

```sh
cd kiwm && make
```

Toda dependência de compilação está listada uma única vez, no `Build-Depends`
do `debian/control`; no Debian/Ubuntu, `sudo ./scripts/install-build-deps.sh`
as instala.

### Verificações e pacotes

```sh
make lint   # todos os componentes com -Werror, cppcheck, verificações de .po/.desktop/scripts
make deb    # dist/: .debs kidesktop-core e kidesktop-base para esta distro
```

O GitHub Actions roda `make lint` no Ubuntu 22.04, 24.04, 26.04, Debian 12 e Debian 13 a
cada push e pull request (`.github/workflows/ci.yml`).
Os *pacotes de release* (`.github/workflows/release.yml`) geram o `.zip` do
código-fonte e o `.deb` para essas quatro distros: automaticamente para uma tag
ou release estável (`v1.0.0` em diante, sem `-sufixo`), anexados àquela
release; para uma pré-release (`v0.x.y`, `v1.2.0-rc1`) apenas sob demanda --
"Run workflow" com a tag, anexados a uma release marcada como pré-release;
"Run workflow" sem tag mantém os arquivos como artefatos do workflow. O pacote
do Debian 12 também instala no Devuan 5, e o do Debian 13 no Devuan 6 (excalibur).
