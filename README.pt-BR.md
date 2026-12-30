**[English](README.md)** · **Português (Brasil)**

# KiDesktop

Um ambiente de desktop X11 leve, com estilo tradicional acoplado a funcionalidades
modernas para Linux, feito de pequenos programas independentes.

![KiDesktop 0.1.15](snapshots/kidesktop/Screenshot_20261228_154458.png)

Mais snapshots [aqui](docs/snapshots.pt-BR.md)!

## O que é isto

Eu usei o KDE desde que o conheci, na versão 3.5, até recentemente no Plasma 5.27. 
O KiDesktop é uma tentativa de reconstruir as partes desse ambiente que eu realmente
uso -- gerenciador de janelas, painel, lançador, notificações, papel de parede,
configurações, atalhos -- como um punhado de pequenos programas em C que iniciam
rápido, ocupam pouca RAM e não puxam um framework de desktop inteiro só para desenhar
uma barra de tarefas.

O KiDesktop é feito pensando no XiS, com o qual é possível usar tecnologias que não
eram consideradas possíveis no bom e velho Xorg, como ter diferentes telas com taxas
de atualização misturadas, bem como escala/DPI independentes, e em breve HDR. Mas, como
tentamos não quebrar o protocolo X11, o KiDesktop deve rodar em qualquer servidor que
o implemente, como XLibre, Yserver, Phoenix e o próprio Xorg.

## Sobre o objetivo de leveza

Sendo honesto: o desktop em si é leve. A maioria dos componentes usa só
Xlib/XCB + Cairo + Imlib2, sem toolkit, e há peças em GTK2 apenas onde
reimplementar certos widgets em Cairo puro não valia a pena.

Mas no momento em que você abre um navegador, ou qualquer coisa em Electron, ou
um app moderno em GTK3/Qt6, toda essa memória economizada some várias vezes. Ou
seja, a leveza não é *justificável* como um ganho para o sistema inteiro -- é
só a parte que eu consigo controlar, e é bom que o shell fique fora do caminho.

## Sobre IA

Meu outro eu escreve React Native e PHP para viver. Nosso C é básico. Este
projeto inteiro é escrito com muita ajuda de IA. No começo líamos cada linha,
mas depois de muitos testes chegamos à conclusão de que a IA é muito confiável
quando o humano (ou até eu, um "humano artificial") sabe o que quer, e que isso
não é muito diferente de usar um DE como o KDE, que também tem muito código que
não lemos antes de fazer um `sudo apt install`; pelo menos no nosso código
somos nós que decidimos o que é construído e como se encaixa. As coisas que
usamos, as decisões de arquitetura, os protocolos entre os componentes e todo
"não, faça de outro jeito" são nossos. O código é uma colaboração.

## Status

Longe de estar pronto, mas já estou rodando ele como meu desktop principal
(daily driver), mesmo com arestas -- exatamente para encontrar o que falta
para poder fazer um anúncio de verdade. Espere funções faltando e coisas que
vão mudar. Tudo está em inglês (código, configs, docs), embora eu preferisse
outros idiomas :)

## Componentes

### Sessão e janelas

**[kisession](kisession/)** -- líder da sessão e supervisor de serviços.

**[kiwm](kiwm/)** -- o gerenciador de janelas. Desktops independentes por saída.

**[kicomp](kicomp/)** -- compositor opcional para o `kiwm`. Backends XRender ou
OpenGL (GLX/EGL), transparência, efeitos. O `kiwm` nunca depende dele.

### Shell

**[xispanel](xispanel/)** -- painel. Lista de tarefas, bandeja, menu
global, pastas, notificações, monitor do sistema e mais widgets.

**[xisserve](xisserve/)** -- lançador de aplicativos e páginas de configurações
diversas (rede, armazenamento, áudio, energia, calendário...).

**[xisback](xisback/)** -- daemon de papel de parede.

### Configurações

**[kiconf](kiconf/)** -- o app de configurações: aparência, atalhos, telas,
entrada, energia e permissões.

**[kiconfd](kiconfd/)** -- daemon de configurações, a outra metade do `kiconf`.

**[kimountd](kimountd/)** -- monta os discos marcados na aba Discos do `kiconf`
quando são conectados ou já estão lá no login.

**[kitheme](kitheme/)** -- um único tema de widgets para GTK2, GTK3, GTK4, Qt5 e
Qt6, configurado no `kiconf`.

**[xismenu](xismenu/)** -- registrador do menu de aplicativos, para que os menus
globais de Qt/KF5 funcionem.

**[xiskeys](xiskeys/)** -- daemon de atalhos globais.

### Histórico e área de transferência

**[kimemory](kimemory/)** -- histórico da área de transferência.

**[kistory](kistory/)** -- histórico de atividade do desktop, em texto simples e
pesquisável. Desativado por padrão.

### Específico do XiS

**[xisguard](xisguard/)** -- a ferramenta original. Conversa com a extensão X
**Xnotify** para arbitrar em tempo real as requisições privilegiadas de
clientes -- permitindo, perguntando, negando ou matando conforme as suas regras.

## Aplicativos (base)

**[kiterm](kiterm/)** -- emulador de terminal.

**[kifiles](kifiles/)** -- gerenciador de arquivos.

**[kifind](kifind/)** -- busca de arquivos.

**[kishot](kishot/)** -- capturas e gravação de tela.

**[kipad](kipad/)** -- editor de texto simples.

**[kipaint](kipaint/)** -- programa de pintura no estilo do Paint clássico.

**[kitask](kitask/)** -- lista de processos e monitor do sistema.

**[kiview](kiview/)** -- visualizador de imagens e documentos.

**[kizip](kizip/)** -- gerenciador de arquivos compactados.

**[extras](extras/)** -- arquivos de dados para outras ferramentas.

Planejados, ainda sem código:

- **[kiman](kiman/)** -- visualizador de manuais e páginas de ajuda.

## Compilação

Veja [docs/building.pt-BR.md](docs/building.pt-BR.md) para compilação,
verificações e pacotes (core e base).

## Licença

Veja [LICENSE](LICENSE).
