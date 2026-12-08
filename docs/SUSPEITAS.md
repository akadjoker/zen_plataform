# Suspeitas

Coisas que parecem erradas mas que nenhum teste mostrou, ou que se corrigiram sem as poder correr. Uma correccao so entra
com um teste que falha antes e passa depois; o que nao se consegue fazer falhar fica aqui, com o que faltou para o provar
e onde esta no codigo. Quando uma suspeita se prova (ou se desfaz) sai desta lista e a razao fica na mensagem do commit.

Cada entrada diz: onde, o que se suspeita, porque nao esta provado, e o que seria preciso.

## Corrigido sem correr em Windows (a confirmar numa maquina Windows)

Windows nao corre aqui (nao ha wine). Estas quatro vinham da lista da ronda 3 e a ronda 4 corrigiu-as pela documentacao da
API, em correccoes simples e locais que o MinGW compila com `-Wall -Wextra` sem avisos, mas nenhuma foi corrida:

- `src/io_win32.c`, `h_read`: `ERROR_BROKEN_PIPE` e fim de ficheiro, nao erro.
- `src/io_win32.c`, `io_platform_open_file`: `INVALID_FILE_ATTRIBUTES` ja nao conta como pasta (um pipe com nome ou um
  dispositivo abertos pelo `CreateFileW`).
- `src/io_win32.c`, `h_flush`: um fluxo aberto so para leitura nao chama `FlushFileBuffers` (da `ACCESS_DENIED`).
- `src/backend_win32.c`, `handle_drop` e `clip_hdrop_as_uris`: o comprimento do caminho pergunta-se primeiro e os buffers
  alocam-se desse tamanho (antes cortavam acima de 1039 e de 519 caracteres).
- `src/core.c`, `time_base` (o relogio de `time_nanos`): o ramo `InterlockedCompareExchange64` nunca correu.

O que falta para as dar por provadas: largar um ficheiro com um caminho de mais de 260 caracteres numa janela, ler de um pipe
com nome cujo escritor fecha, abrir `\\.\pipe\x`, e chamar `io_flush` num fluxo `"rb"`.

A ronda 4 leu tambem a metade do job object do `process_kill_tree` (`src/process_win32.c`, vinda de um patch escrito sem compilar) e
corrigiu o que a leitura mostra errado (compila com o MinGW sem avisos; `tests/test_win32_review.c`, `test_process`, compilado e nunca corrido):

- `ResumeThread` sem ver o resultado: se falhasse, o processo ficava suspenso para sempre e lia-se como a correr; agora termina-o, fecha os
  handles e devolve 0.
- `free_slot` fechava e apagava o registo acabado mais antigo antes de o `CreateProcessW` ter corrido: um spawn que falhava fazia a tabela
  esquecer um registo; agora so sai quando o processo novo existe.
- `exit_code = 0` inventado depois de `TerminateProcess` / `TerminateJobObject`: um processo que acabou sozinho um instante antes perdia o
  codigo; agora espera e le o codigo que ele tem. E um `TerminateProcess` num processo que acabou sozinho entre o `refresh` e a chamada falha com
  `ACCESS_DENIED` e o `process_kill` devolvia false; agora vee-se se ja acabou.
- um id acima de 32 bits lia-se como o `DWORD` da esquerda (`id + 2^32` acabava o filho), como no POSIX.

Lido e deixado, por estar certo pela leitura: o job so e criado depois do `CreateProcessW` (nenhum handle a vazar se este falha) e fecha-se se o
`AssignProcessToJobObject` falha (Windows antes do 8, ou um processo ja dentro de um job que nao aninha: corre sem job e o `process_kill_tree`
so acaba o processo, agora dito em `platform.h`); o PID nao se reutiliza enquanto o registo guarda o handle do processo. Falta numa maquina
Windows: correr `test_process` (o `cmd` e o `ping` que ele corre acabam juntos; um `ping` lancado com `start /b` de um `cmd` que ja acabou tambem), e ver um
processo que e lancado de dentro de um job que nao aninha (Windows 7) a correr sem job.

## Ficou por provar

1. `src/fs_win32.c`, `enum_dir`: um nome de ficheiro com um surrogate sem par (o NTFS deixa). A suspeita da ronda 3 era que
   `win32_narrow` falha e a listagem inteira e abandonada. Pela documentacao do `WideCharToMultiByte`, sem
   `WC_ERR_INVALID_CHARS` (que `win32_narrow` nao passa) o UTF-8 troca o surrogate por U+FFFD e a chamada **nao falha**, por
   isso a listagem continua; o que acontece e o caminho dessa entrada trazer U+FFFD e nao abrir o ficheiro. Nao se mudou nada;
   falta uma maquina Windows com um ficheiro assim para ver.
2. `src/ui/stb_truetype.h` e `ui_font.c`: o stb_truetype nao valida o que esta dentro de uma tabela (offsets de subtabelas,
   contornos), por isso uma fonte feita para o rebentar rebenta-o. A ronda 4 recusa os ficheiros que nao sao fontes e as fontes
   cortadas (as tabelas do directorio passam do fim dos dados), que e o caso comum; uma fonte de uma origem que ninguem
   confia continua a nao dever carregar-se. Falta um fuzzer de fontes (o stb nao se salva sem a validacao toda).
3. `src/ui/ui_dialog.c`: o dialogo de ficheiros assume caminhos com `/`: a barra de caminho parte por `/`, o botao "Raiz" vai
   para `/`, "Home" usa `getenv("HOME")`, e `dlg_confirm` junta com `/`. Num caminho do Windows (`C:\Users\x`) a barra mostra
   um segmento so e clicar nele leva a `/C:\Users\x`. Falta correr o dialogo em Windows.
4. `src/ui/ui_dialog.c`, `fmt_date`: com uma data fora do que `localtime_r` converte (acima de 6,7e16 segundos) `lt` fica por
   inicializar e o `strftime` escreve lixo. Nao ha ficheiro com essa data; nao se mudou.
5. `src/ui/ui_layout.c`: com mais de 7 contentores aninhados (`UI_MAX_CONTAINERS` 8) `ui_push_container` nao empurra e o
   `ui_pop_container` correspondente tira o contentor de fora; e um `zui_*_end` a mais tira a raiz e o `ui_top` seguinte indexa
   `containers[-1]`. So acontece com uso errado (pares desequilibrados) ou aninhamento absurdo.

## `process_kill_tree` (POSIX): o que resta depois da revisao da ronda 4

Provado por `tests/test_process_pidreuse.c` (um namespace de pids proprio, onde o proximo pid se poe a mao; salta onde o sistema nao deixa criar namespaces
sem privilegios): com o lider acabado e esperado e um neto vivo o numero continua ocupado (o POSIX: um id de processo nao se reutiliza enquanto
existir um grupo com esse id), e com o grupo vazio o numero volta a quem o pedir, que pode liderar um grupo dele. O registo sabe agora se o grupo tinha gente
(`group`, lido quando o filho e esperado e relido em cada entrada na tabela), e um registo acabado com o grupo vazio nao sinaliza nada. Resta:

- **A janela entre duas chamadas.** O ultimo membro do grupo sai, o sistema da o numero a um estranho que lidera o grupo dele, e o programa chama
  `process_kill_tree` antes de qualquer outra funcao de processos ter relido o registo: o registo ainda diz "tem gente" e o `kill(-pid)` apanha o estranho. So
  acontece com a volta dos pids (ate `pid_max`, 4 M neste sistema) dentro dessa janela; o unico remedio completo era nao esperar pelo lider enquanto o grupo tiver
  membros (zombies enquanto durar), o que e pior. Documentado em `platform.h`.
- **Quem sai do grupo escapa** (`setsid`, `setpgid`: um daemon que se desliga, uma shell com controlo de tarefas): fica fora do alcance. Testado
  (`test_kill_tree_escaped`) e documentado; uma arvore verdadeira no Linux pedia um cgroup (nao ha privilegios para isso aqui) ou o `PR_SET_CHILD_SUBREAPER` mais
  uma varredura de `/proc`, que nao e portavel.
- **Outro `waitpid` do programa** (um `SIGCHLD` ignorado, um `waitpid(-1)`): o filho acaba e o numero fica livre logo; o registo diz `-1` (ja era assim) e o grupo
  olha-se na hora; se o programa esperar pelos filhos por conta propria a janela acima abre-se mais depressa.
- O `process_kill_tree` espera pelo lider (como o `process_kill`) com o fecho da tabela; um lider em estado `D` (disco morto) bloqueia as outras funcoes.

## draw2d: linhas e rectangulos com coordenadas muito grandes

- `src/draw2d.c`, `draw_line`: percorre todos os passos da recta, tambem os de fora do framebuffer. Medido (Release, um CPU):
  uma linha de 1280 px visiveis demora 8 us, uma de 200 milhoes de px com 1280 visiveis demora 539 ms (um soluco de meio
  segundo numa frame) e uma diagonal de 2 milhoes de px 7 ms. `draw_rect` e `draw_round_rect` (contorno) usam-na. Um programa
  que projecte linhas em perspectiva ou desenhe guias "ate ao infinito" apanha-o. A correccao e cortar a recta ao
  framebuffer e ao recorte antes do ciclo mantendo os mesmos pixeis (saltar para o primeiro passo visivel com a formula do
  erro de Bresenham e parar quando sai, que uma recta nao volta a entrar num rectangulo), validada contra a versao actual em
  milhoes de rectas aleatorias; nao se fez porque a igualdade bit a bit e delicada e ninguem desenha essas rectas hoje.
- `draw_line` (`x1 - x0`) e `draw_round_rect` (`x + w`) tem overflow de inteiro com sinal (UB) para coordenadas perto de
  INT_MIN e INT_MAX; `draw_fill_rect` e o recorte ja foram arranjados na ronda 2 para a largura INT_MAX. O teste
  `test_render_any_geometry` fica nos +-2^20, onde nada rebenta.

## Rato capturado em X11 (`MOUSE_MODE_CAPTURED`)

A ronda 4 mediu-o com `examples/bench_input_x11` (rato de 125 Hz a 8000 Hz: a soma dos deltas bate certo com o movimento
real, sem saltos), mas ha uma perda que se prova com o mesmo programa:

- **Um arranco rapido perde movimento.** O rato fica confinado a janela (`XGrabPointer` com `confine_to`) e a biblioteca so o
  manda de volta para o centro uma vez por frame; num arranco que passe de meia largura da janela numa frame o ponteiro bate na
  parede e o resto do movimento nao chega. Medido (`captured flick 8 px at 8000 Hz`, janela de 600 px, 60 fps, 1066 px por
  frame): 17 940 de 64 000 px chegam, 72 % perdidos. Numa janela de 1920 px a 60 fps a perda comecaria por volta de 57 600
  contagens por segundo (conta, nao medido). A correccao e usar o movimento em bruto do XInput2 (`XI_RawMotion`, `valuators` aceleradas e sem
  limite, sem depender do ponteiro) em vez de contar a diferenca de posicoes. Nao se fez porque: (a) o XTest (e dispositivos
  de entrada absolutos, tablets e maquinas virtuais) manda valores absolutos nos eventos em bruto, por isso era preciso
  distinguir dispositivos relativos de absolutos e manter o caminho antigo para eles; (b) os testes de captura
  (`test_mouse_captured*` em `test_input_x11` e `test_mouse_x11`) injectam posicoes absolutas e teriam de passar a injectar
  movimento relativo. A deteccao do eco do aviso so pela posicao, a janela capturada que ninguem bombeia nunca avisada e o
  delta perdido quando o `reanchor` e armado durante a compactacao (as tres notas da ronda 3) deixam de existir com o
  movimento em bruto.
- O Xvfb nao tem rato real, compositor nem vsync: a perda acima e determinista (o servidor corta o movimento no limite da
  janela) mas a velocidade a que um rato de verdade a faz acontecer so se sabe com um rato.

## Limpeza dos temporarios de `io_save_file`

- Windows: `io_platform_clean_stale_temps` nao faz nada, por isso um programa que morra a meio de uma gravacao deixa o
  temporario (`caminho.zsave-<hex>.tmp`) para sempre. Falta uma implementacao com `FindFirstFileW` e `OpenProcess` que se possa
  correr; os identificadores de processo do Windows sao reaproveitados depressa, por isso a limpeza apanharia menos.
- POSIX: o dono do temporario e visto com `kill(pid, 0)`. Dois contentores que partilham uma pasta (volume montado) e correm o
  mesmo programa nao veem os pids um do outro: um pode apagar o temporario de uma gravacao do outro que ainda decorre (essa
  gravacao falha com "cannot rename", o ficheiro antigo fica intacto). Nao se provou porque exige dois espacos de pids; a
  defesa seria olhar tambem para a data de modificacao do temporario.
- A pasta le-se no maximo 256 entradas (`STALE_SCAN_MAX`, o "." e o ".." contam), para que a primeira gravacao numa pasta
  gigante nao a leia toda: numa pasta com mais de 256 entradas so se limpam os temporarios que caiam nas primeiras 256 pela
  ordem em que o sistema de ficheiros lista, que numa pasta com indice por hash nao e a ordem de criacao; os outros ficam.
  Falta uma forma de continuar a leitura nas gravacoes seguintes (um DIR* ou um cookie por pasta) se isso importar.
- Os temporarios do nome da ronda 3 (`caminho.<hex>.tmp`, sem a marca `.zsave-`) nao se limpam: nao se distinguem de um
  ficheiro de outro programa.

## O clip em vigor da zen_ui (ramo zen-ui-clip)

Desde o commit do grupo e da janela, `zui_listbox`, `zui_group_begin` e `zui_window_begin` cortam o clip que poem pelo que esta em vigor
(`ui_rect_within`) e `ui_hovered` pede que o rato esteja dentro de `ui->clip`: o que um painel esconde nao desenha nem apanha o rato.
A regra para quem escreve um widget: quem poe `ui->clip` por atribuicao (e nao por `ui_push_container`, que o guarda e o repoe) tem de o
repor antes de abrir um grupo, uma janela ou uma lista, senao estes cortam-se pelo clip velho. O dialogo de ficheiros fazia-o
(`ui->clip = sb`, `= hr`) e a lista de ficheiros saia vazia; corrigido (`ui->clip = panel` antes do grupo `dlg_files`) com o teste
`test_dialog_flow` (`text_visible`). O contorno e o fundo desse grupo passam a ver-se (antes pintavam-se com o clip velho).

- `zui_statusbar_begin` poe `ui->clip = bar` sem cortar pelo clip em vigor (a barra e do ecra todo, em baixo; dentro de um painel mais
  pequeno o conteudo sairia). Nao se mexeu: nao ha teste que o mostre e nenhum exemplo a poe dentro de um painel.
- Um widget que a janela esconde ja nao apanha o rato (por leitura do codigo, `ui_hovered`); o teste de "um widget rolado para fora de
  um grupo nao apanha o rato" nao existe. Os exemplos `demo_widgets_pixel` e `demo_dock_pixel`, guiados com cliques por um Xvfb
  privado (menus, combo, lista, arrastar janelas), ficam pixel a pixel iguais aos da main, com a unica excepcao do contorno do grupo
  do dialogo de ficheiros.

## Nucleo: o que as tres rondas de bordas e da comparacao com GLFW e SDL deixaram (ramos core-edge-bench, core-round2 e core-round3)

Fechado e retirado desta lista (provas nos testes e nas mensagens dos commits; `docs/COMPARACAO_CORE.md` tem os numeros): o GLX
tocado no `platform_init`, `window_set_vsync` numa janela de pixeis, tamanhos de janela fora do que o protocolo leva, a janela que
ficava no ecra depois de `window_destroy`, o ponteiro de janela `NULL` (contrato em `platform.h`, `tests/test_null_handles.c`), a
destruicao de uma janela dentro do gancho de eventos, do teste de acerto ou da frame do `app_run` (agora tambem no web, onde cada
frame do navegador e um ambito, no Wayland dentro da espera e do `window_swap`, e no Windows dentro do teste de acerto e da chamada
de tempo real), o titulo acima do pedido maximo do servidor, a tabela de teclas, o `XOpenIM` com o servidor de metodo parado e com
`XMODIFIERS` vazio (abre-se na primeira tecla), a copia do `stb_image` da zen_ui, o KeyPress de keycode 0 de outro cliente (teste
dirigido que nao depende do sanitizador), o `key_mods` que ia ao servidor em cada chamada, a espera por eventos que nao havia
(`platform_wait_events`, `platform_wake`, `app_run_events`), e o que os fuzzers encontraram (`tests/fuzz`, `tools/fuzz.sh`). O que fica:

- **A espera por eventos foi medida em Wayland contra o GLFW e o SDL2 na ronda 4 (ver abaixo), mas nao corrida no Windows, no Android nem no web.** X11 (Xvfb) e
  Wayland (o compositor de teste, em-processo) correm os mesmos testes (`tests/wait_common.h`); o fake corre-os sob o TSan. O Windows
  (`MsgWaitForMultipleObjectsEx`) compila com o MinGW e nunca correu; o Android (`ALooper_pollOnce`) nao se compilou (sem NDK) e o corpo
  foi verificado contra declaracoes das tres funcoes; o web devolve logo. Para fechar: uma maquina Windows, o NDK e o Emscripten.
- **O que a espera nao espera, por escolha ou porque nao da** (`platform.h` diz-o): um servidor de metodo de entrada que fale por um
  socket proprio e nao pela ligacao X (raro; o GLFW e o SDL ignoram-no tambem); outro fio do programa que leia a ligacao X por conta
  propria (um driver GL ou Vulkan com o xcb) e deixe eventos numa fila com o socket calado (o `backend_gl_worker_*` acorda a espera
  depois de cada chamada sua; para o resto a aplicacao chama `platform_wake` ou espera com tempo); o XInput e o winmm (acorda-se a cada
  8 ms com um comando ligado e a cada segundo sem nenhum); e um comando de jogo que mande eventos sem parar (um joystick com ruido no
  eixo) acorda a espera sem parar: nao ha como ligar os comandos sem os ler.
- **A espera acorda a cada 0,1 s enquanto uma tecla esta premida numa janela com o foco** (a verificacao do `sync_stuck_keys`, um
  `XQueryKeymap` e um `XkbGetState`, para o caso de o servidor nunca ter mandado a libertacao). Um evento nao a substitui (e o evento que
  se perdeu); o que a evitaria era confiar que o servidor manda sempre a libertacao, o que o codigo ja deixou de fazer por causa de
  gestores de janelas e metodos de entrada que a engolem.
- **O `window_begin_frame` le o descritor do inotify dos comandos em cada volta** (um `read` que da `EAGAIN`: uma chamada ao sistema por
  frame, sem custo medido em instrucoes). Com a espera, a leitura so seria precisa depois de o `poll` o dar pronto; nao se mexeu.
- **O metodo de entrada interno do Xlib (a tabela de compose) paga-se na primeira tecla** (47,6 M de instrucoes, 10 a 30 ms, uma vez)
  quando `XMODIFIERS` esta vazio ou aponta para um servidor que nao corre; o arranque custa 5,0 M (era 52,8 M) e uma janela criada e
  destruida 66,6 k (era 109,3 k). Um programa que nao leia teclas nao o paga; um que as leia tem um soluco de uma ou duas frames na
  primeira. O custo por tecla depois disso e o mesmo (3352 contra 3351 instrucoes). O `XCreateIC` por janela custa o que custava, agora
  na primeira tecla.
- **A lista de eventos da frame (256) perde o que chega depois de cheia** (`FRAME_EVENT_MAX`): o estado (`key_down`, botoes, roda,
  posicao) e as filas de teclas (15) e de texto (31) ficam exactos, a lista fica com os primeiros 256 e so deixa entrar, cheia, um
  evento de ponteiro, tamanho ou posicao ao tirar outro destes. Um programa que siga so o fluxo de eventos (um editor de texto) e passe
  mais de 256 eventos numa frame perde as teclas do fim. Esta documentado e fixado em `tests/test_core_edge.c`.
- **Destruir a janela num gancho no Windows, no web e no Android: so se provou por leitura (e no fake, a sequencia do ambito).** O
  teste de acerto e a chamada de tempo real do Windows correm entre `core_scope_enter` e `core_scope_leave` (`tests/test_win32_review.c`,
  compilado, nunca corrido); o web abre um ambito por frame (`main_tick`, nao compilado: sem Emscripten); o Android corre o mesmo codigo
  da secretaria.
- **Windows: so se compila, e agora com um teste por cada correccao da leitura** (`tests/test_win32_review.c`: o teste de acerto e a
  chamada de tempo real que destroem a janela, tamanhos e posicoes de INT_MAX, o vsync de uma janela de pixeis, os caminhos de um
  arrasto que viviam menos do que o evento, um HDROP que nao e um, a area de transferencia com texto sem NUL, um DIB maior do que o
  bloco e uma lista de ficheiros que nao acaba). Nenhum se correu: sem Windows nem wine. O IME (`imm_composition`) so se corrigiu pela
  documentacao do `ImmGetCompositionString`, sem teste (precisava de um IME). Falta correr o ficheiro numa maquina Windows.
- **O dono morto do clipboard lembra-se pelo id da janela.** Um cliente novo pode receber o id de janela de um cliente que morreu
  (o servidor reaproveita a base dos ids); se o anterior estava marcado como morto, os pedidos ao novo falham durante 10 s. Um dono
  parado de verdade ainda tem os seus ids e o servidor larga a seleccao quando o cliente morre, por isso nao se viu fora de um teste
  que mata e recria clientes depressa. A defesa seria juntar o numero de serie da seleccao.
- **Wayland: medido contra o GLFW e o SDL2 num compositor de teste (ronda 4), com o que isso nao diz.** `docs/COMPARACAO_CORE.md`, "Quarta ronda". O
  compositor e o de `tests/test_input_wayland.c` como programa proprio (`bench/compare/wl_compositor`, mais um `wl_output`), nao um compositor a serio: nao tem
  dispositivo de dados, buffers partilhados (o Mesa renderiza por software e passa pelo `wl_shm`) nem decoracoes; os tempos de um compositor real (que compoe e
  pede frames) nao sao estes. As seccoes do X11 correm no Wayland contra ele (`tests/test_core_edge_wayland.c`); o clipboard do Wayland tem agora o seu teste
  (ronda 6); o arrastar e largar e as decoracoes do lado do compositor continuam sem teste de bordas. O backend Wayland so tem janelas `RENDER_GL` (`window_create` com `RENDER_PIXELS` falha:
  "the Wayland backend has only RENDER_GL windows so far"), por isso as tabelas Wayland sao todas com GL. Mil `platform_init` / `platform_shutdown` demoram 17 s a 70 s
  (compilar o keymap do xkbcommon em cada um).
- **Os fuzzers correram 10 minutos cada, com semente fixa, nao horas.** `fuzz_images` (PNG e BMP, e a copia do stb da zen_ui),
  `fuzz_paths`, `fuzz_x11_events`, `fuzz_clipboard_x11`, `fuzz_touch` (o que o XInput 2, o WM_TOUCH e os backends tacteis entregam ao
  nucleo) e `fuzz_wayland` (um compositor hostil). Os eventos XInput 2 em si nao se alcancam por outro cliente (o `XSendEvent` recusa
  eventos genericos e o Xvfb nao tem dispositivo tactil): so um servidor hostil os manda, e para isso faltava um servidor X falso a
  falar o protocolo; o `fuzz_wayland` manda mensagens legais de significado absurdo, porque a libwayland do cliente larga a ligacao
  que ouve ou manda uma mal formada. Faltam o arrastar e largar fora do X11, o ibus a falar com a biblioteca com bytes de
  fuzzer, e correr tudo `ZP_FUZZ_SECONDS` de horas.
- **Em `libX11` a recuperacao de um erro de E/S (o servidor morto) e acusada pelo TSan** (`unlock of an unlocked mutex` dentro do
  `XPending` da ligacao partida): a seccao "the server goes away while waiting" de `tests/test_wait_x11.c` salta-se sob o TSan; corre
  nas compilacoes Release e ASan.
- **`platform_wake` depois de um `fork`**: o filho herda o descritor e acorda o pai. Um programa que faca `fork` sem `exec` e chame
  `platform_wake` no filho vai acordar a espera do pai; nao se tratou (`pthread_atfork`).
- **`process_spawn` apos `fork` usa `fprintf`.** Nao se reproduziu um bloqueio com o lock do `stderr` tomado por outro fio (o glibc 2.39
  reinicia os locks do stdio no filho); com outra libc podia haver. Trocar o `fprintf` por um `write` e trivial; nao se fez sem prova.

## Clipboard, texto das teclas e a seleccao PRIMARY (ronda 5, ramo core-round5)

Corrigido, cada um com um teste que falhava antes e passa depois (o que so se leu fica dito abaixo):

- **Web: Ctrl+V, Shift+Insert, Ctrl+C... nao faziam nada.** O callback das teclas devolvia `EM_TRUE` (preventDefault) para todas, por isso o
  browser nunca disparava `paste`, `copy` e `cut`, e `clipboard_get` so via o que a propria pagina tinha posto. Agora as teclas do clipboard
  (Ctrl ou Meta com V, C, X; Shift+Insert, Ctrl+Insert, Shift+Delete) ficam para o browser, e `web/pf_web.js` ouve os tres eventos
  (`src/backend_web.c`, o comentario "the clipboard keys and the browser's paste, copy and cut events" tem a ordem toda). Provado num Chrome sem
  janela (`tests/web/run_clip_web.js`, `examples/clipboard_web.c`) com teclas reais (`Input.dispatchKeyEvent` com o comando de edicao) e eventos
  sinteticos, em `http://insecure.test` (http simples, `navigator.clipboard` indefinido) e em `http://localhost` (contexto seguro), lendo o
  clipboard do sistema de volta: 50 verificacoes passam; a mesma pagina feita com o `origin/main` falha 37 (Ctrl+V nao cola e escreve um "v",
  Ctrl+C nao copia nada, Ctrl+A escreve um "a", em http simples nada chega ao clipboard).
- **Web: Ctrl+letra escrevia a letra.** Agora `webkey_types_text` (`src/web_key_rules.h`, testado no host por `test_web_keys`): nada com Ctrl
  ou Meta, excepto AltGr (Ctrl+Alt com `getModifierState("AltGraph")`).
- **X11 e Wayland: Ctrl+1, Ctrl+menos, Ctrl+virgula, Super+a escreviam o caracter** (o Xlib e o xkbcommon so dao controlo para as letras e alguns
  simbolos; Ctrl+espaco deu espaco no Windows). Agora nenhuma tecla com Ctrl ou Super escreve (a regra esta em `platform.h`); AltGr, tecla
  morta e IME continuam a escrever. Testes em `test_input_x11` (XTest, teclas reais), `test_input_wayland`, `test_events` (fake, com
  `fake_key_text`). Win32 corrigido em `handle_char` e escrito em `test_win32_input` mas so compilado (nao ha Windows).
- **X11: um `SelectionClear` velho apagava o que se acabara de por.** `clipboard_set(NULL)` seguido de `clipboard_set("x")` mandava o conteudo
  novo para o lixo no proximo bombeamento (o servidor manda o SelectionClear ao largar a posse; ele espera na fila). Agora pergunta-se ao servidor
  quem e o dono antes de libertar. `test_stale_selection_clear`.
- **PRIMARY** (`clipboard_has_primary_support`, `clipboard_set_primary`, `clipboard_get_primary`): X11 (o mesmo codigo de servir, ler e INCR do
  CLIPBOARD, uma tabela por seleccao), Wayland (`zwp_primary_selection_device_manager_v1`), o fake (segundo buffer); Win32, Android e web dizem
  que nao ha. Testado no X11 com dois clientes (dono de fora, dono nosso, INCR de 1 MB, dono que morre a meio, CLIPBOARD e PRIMARY independentes),
  no Wayland contra o compositor de teste (que faz de "outro programa") e com o alvo do fuzz alargado.

O que ficou por fazer ou so se leu:

- **A PRIMARY do Wayland so correu contra o compositor de teste**, nao contra o GNOME, o KDE ou o wlroots (o CLIPBOARD tambem: ver a ronda 6).
- **Web, so Chrome.** O Firefox e o Safari nao se correram (o Firefox nao fala CDP). Lido, nao provado: que o `paste` chegue no mesmo tick do
  `keydown` (e o que o Chrome faz, e o que mantem a ordem; se outro browser o fizer mais tarde a tecla fica presa ate ao fim do tick e sai sem o
  texto, sem pior do que antes), que o Firefox dispare `copy` sem selecao, e que o Safari deixe o `execCommand("copy")` da pagina fora de um
  gesto (o texto fica pendente para o proximo gesto, `pf.pending` em `web/pf_web.js`). O AltGr provou-se com um `KeyboardEvent` sintetico com
  `modifierAltGraph`, nao com um teclado alemao a sair de um Windows. Nao ha IME na web (o canvas nao e editavel).
- **Web com threads.** Tres builds correram a mesma pagina no Chrome: sem threads (50 verificacoes), com `-pthread` e o programa no
  thread do browser (25, so contexto seguro: o `SharedArrayBuffer` nao existe em http simples, logo uma build com threads nunca corre na
  pagina do problema) e com `-sPROXY_TO_PTHREAD` e o programa num worker com `OffscreenCanvas` (25). No worker uma frame nao se pode
  correr dentro do evento `copy` (esperar pela do worker nao serve: a frame do worker depende do agendador de frames da pagina, que nao corre
  enquanto o thread do browser espera); o texto que o programa poe uma frame depois sai por `navigator.clipboard`, dentro da activacao do
  utilizador, o que funcionou no Chrome. Em compensacao os `EM_ASM` que tocam na pagina passaram a `MAIN_THREAD_EM_ASM` (iguais sem threads; num
  worker o `Module.canvas` e um OffscreenCanvas e o `document` nao existe: o `hasAttribute` do `data-fill-window` rebentava a criacao da
  janela). O que **nao** se tocou: o arrastar de ficheiros (`pf_web_drop_*`, o MEMFS e por thread; num worker o ficheiro largado nao seria visto).
- **Win32 so compilado.** A regra em `handle_char` (Ctrl sem Alt cala; AltGr e Ctrl+Alt) e o `test_chord_text` de `test_win32_input.c` estao
  escritos e o MinGW compila-os com `-Wall -Wextra`, sem nunca correrem. Falta uma maquina Windows (e uma disposicao com AltGr) para ver Ctrl+espaco
  e AltGr+tecla.
- **Custo.** Sem valgrind (nao esta instalado) nem `perf` (o kernel nao deixa: `perf_event_paranoid` 4), as instrucoes contaram-se com um
  contador por `ptrace` (um passo de cada vez) entre dois marcadores, uma `window_begin_frame` com 100 eventos ja na fila do servidor, depois de
  abrir o metodo de entrada: tecla simples 362343 e 362593 instrucoes (antes) contra 362620 e 362593 (depois), ruido entre corridas do mesmo
  binario de 1700; Ctrl+tecla 364936 contra 329746 (menos: ja nao chama `Xutf8LookupString`); movimento 209711 contra 209711 e 209738. Wayland, web e
  Win32 nao se mediram (um teste de mascara por tecla).

## Clipboard do Wayland, selecao perdida, e o que a ronda 6 deixou escrito para depois (ramo core-round6)

Fechado, com testes que nao existiam antes (a API e nova, por isso "falhava antes" e "nao compilava antes"):

- **Wayland: `clipboard_set*`, `clipboard_get*`, `clipboard_has_data`, imagens PNG, listas de URI e tipos proprios** por `wl_data_device`
  (`src/backend_wayland.c`, seccao "the selections"). Um so codigo serve o CLIPBOARD e a PRIMARY (`WSEL_CLIPBOARD`, `WSEL_PRIMARY`; so as
  chamadas com nomes diferentes dos dois protocolos tem um envolucro `sel_*_proxy`). O que o protocolo permite, e o que acontece, esta
  em `platform.h` ("Wayland (wl_data_device ...)"): a fonte e da ligacao e nao da janela (destruir a janela mantem o conteudo; sem janelas,
  `platform_wait_events` serve-o); nao ha gestor de clipboard no protocolo, por isso o conteudo morre com o `platform_shutdown` ou com o
  processo; a seleccao so se toma com o serial de um evento recente e a janela com o foco (sem eles o compositor ignora ou cancela, e a
  chamada ja devolveu true); a dos outros so chega a quem tem o foco; o fim dos dados e o fecho do pipe (um dono que morre a meio deixa um
  texto mais curto sem aviso; um PNG cortado nao descodifica).
- **Escrita sem bloquear.** O que os outros leem de nos escreve-se do ciclo de eventos (`sel_send_service`, chamado na bomba e na espera)
  em pipes nao bloqueantes, ate 16 leitores, prazo de 10 s mais 4 ms por KB, sem SIGPIPE; a espera acorda por POLLOUT e pelo prazo.
  Antes (PRIMARY da ronda 5) a escrita corria dentro do `send` e um leitor que nao lia segurava o programa ate 10 s. Provado: um leitor
  que segura o pipe com 100 KB por ler durante 13 s (6065 frames, a mais lenta 5,8 ms; o nosso lado fechou aos 10,41 s) e um que fecha
  logo.
- **Tipos**: texto sai como `text/plain;charset=utf-8`, `text/plain`, `UTF8_STRING`, `TEXT` e `STRING` (Latin-1, `?` para o que nao cabe);
  entra o primeiro que o dono listar (`text/plain;charset=iso-8859-1` nao e texto). A PRIMARY passou a oferecer os mesmos nomes (antes so tres).
- **`EVENT_SELECTION_LOST` e `clipboard_owns(SelectionKind)`**: X11 (`SelectionClear` que apanha entradas que ainda serviamos: o `clipboard_set(NULL)`
  proprio e o clear velho nao contam), Wayland (`cancelled` da fonte que ainda e a nossa) e o fake (`fake_selection_taken`). Cada janela recebe
  o evento uma vez, na frame seguinte a perda; uma janela criada depois nao o recebe. Win32, Android e web: nunca se levanta e `clipboard_owns` da
  false (o Windows tem `WM_DESTROYCLIPBOARD`, nao se escreveu: sem Windows).
- Testes: `tests/test_clipboard_wayland.c` (compositor de teste com o `wl_data_device_manager` a reenviar a seleccao entre clientes, e um segundo
  cliente em `tests/wl_peer.h` que faz de outro programa, com dono hostil: um byte por 200 ms, fecha a meio, segura o pipe, morre a meio; e
  leitor hostil: nao le, fecha logo); `test_clipboard_wayland_nodata` (sem gestor); `tests/test_clipboard_x11.c` (`test_selection_lost`, com clientes
  forkados); `tests/test_events.c` (`test_selection_lost`, fake); o alvo do fuzz do Wayland (`fuzz_wayland`) ganhou os dois lados da seleccao (um dono
  hostil com qualquer lista de tipos e qualquer resposta, a fonte do programa lida e cancelada, e as chamadas `clipboard_*` do programa) e quatro
  entradas no corpus. `tools/check.sh` tem agora a etapa `wayland` (a compilacao Wayland com ASan e UBSan, todos os testes).
- Um defeito achado pelo ASan no codigo novo durante a escrita dos testes: `memcpy` de um ponteiro nulo na conversao para Latin-1.

O que ficou por provar ou por fazer:

- **Nada disto correu num compositor real** (GNOME, KDE, wlroots): so o compositor de teste, que imita a regra do serial e do foco
  (`S.d_reject`: 1 ignora, 2 cancela a fonte, como o Mutter e o wlroots fazem, lido e nao visto). O que o Mutter, o KWin e o wlroots fazem
  com um serial velho, com um serial de `enter` do teclado ou sem foco nao esta verificado; `g.serial` e o ultimo serial de tecla, botao ou
  foco. Um compositor que ignora o pedido em silencio deixa `clipboard_owns` a true.
- **O fuzz do Wayland correu como regressao** (o corpus, mais 150 entradas aleatorias com as operacoes da seleccao carregadas, sob ASan e UBSan, sem
  achados), **nao como libFuzzer** nem durante minutos: `tools/fuzz.sh fuzz_wayland` esta pronto e nao se correu nesta ronda.
- **TSan**: o codigo novo da biblioteca corre so no fio principal; os fios sao do teste (o compositor e o cliente par), que partilham campos sem
  trava (`S.d_sets` e outros, como os testes antigos). A etapa `tsan` do `check.sh` nao inclui a compilacao Wayland e nao se correu em cima dela.
- **Custo.** `window_begin_frame` ganhou uma comparacao por frame (o contador de perdas): com um contador por `ptrace` a passo, uma frame do fake com
  um movimento do rato custou 537, 549 e 541 instrucoes antes (o mesmo binario varia 12 entre corridas) e 555, 558 e 560 depois (cerca de mais 10 a 20 por uma comparacao
  de tres instrucoes: nao se separou do ruido, e o custo de nao haver outra forma de entregar o evento na mesma frame da perda). A bomba do Wayland ganhou um
  ramo (`g.send_n`) e a espera um bloco que so corre com leitores em curso; o X11 nao mudou no caminho dos eventos (so o `SelectionClear`). Nao se mediram
  as do Wayland.
- **Mais de 16 leitores ao mesmo tempo**: o 17.o recebe o fim do pipe logo (`WSEL_SEND_MAX`); sem teste.

### Para a proxima vez (escrito por leitura do codigo, nada disto se comecou)

- **Wayland: metodo de entrada (`zwp_text_input_v3`).** O que existe: teclas mortas e compose por `xkbcommon-compose` (`key_text` em
  `src/backend_wayland.c`), provado por `test_compose` em `tests/test_input_wayland.c` (acento agudo + a da um so `a` com acento; corre porque
  `/usr/share/X11/locale/en_US.UTF-8/Compose` existe). Falta tudo o resto: `backend_set_text_input` e `backend_set_text_input_rect` sao corpos vazios,
  nao ha `text_input_manager` no registo nem em `cmake/wayland.cmake` (o XML esta em `wayland-protocols/unstable/text-input/text-input-unstable-v3.xml`),
  por isso nao ha pre-edicao (`EVENT_TEXT_EDIT`) nem commit de um metodo de entrada. O X11 serve de modelo: `Preedit` (`src/preedit.c`,
  `preedit_draw`) e `b->preedit_dirty` levantam um `EVENT_TEXT_EDIT` no fim da bomba, e o texto confirmado chega por `core_push_char`.
  Tamanho: o cliente (um `zwp_text_input_v3` por assento; `enable` e `set_cursor_rectangle` + `commit` ao ganhar o foco e quando a aplicacao chama
  `window_text_input_start` ou muda o rectangulo; `preedit_string`, `commit_string`, `delete_surrounding_text` aplicados no `done`, com a regra do
  contador de `commit`) sao 250 a 350 linhas; o teste pede ao compositor de teste um `zwp_text_input_manager_v3` e um "metodo de entrada" que
  manda os eventos (mais 150 linhas), com os casos do enunciado: pre-edicao mostrada e trocada, commit, apagar em volta, foco perdido com
  pre-edicao pendente (o protocolo manda `disable` e o cliente tem de limpar a composicao), o cliente destruido a meio. Meio IME e pior do que nenhum:
  se se fizer, que seja tudo.
- **Wayland: janelas `RENDER_PIXELS`.** `backend_create` recusa-as (`"the Wayland backend has only RENDER_GL windows so far"`),
  `backend_lock_pixels` devolve false e `backend_present_pixels` nao faz nada. O que existe para reaproveitar: `shm_buffer()` (um `memfd`, um
  `wl_shm_pool`, um `wl_buffer` ARGB8888 por chamada; as decoracoes desenham-se assim), o ciclo de frame da janela (`frame_cb`, `FRAME_WAIT_MS`,
  `backend_swap`) e o `apply_size`/escala. Falta: dois `wl_buffer` por janela num so `memfd` mapeado (`mmap`) com o `Framebuffer` a apontar para o
  que esta livre (`wl_buffer.release` diz quando), `backend_lock_pixels` entregar o livre (redimensionado quando a janela mudou), `backend_present_pixels`
  fazer `attach`, `damage_buffer` e `commit` (com `wl_surface_set_buffer_scale` para a escala), recriar os buffers ao mudar o tamanho ou a escala, e nao
  haver contexto EGL nem `wl_egl_window` (`create_shell` e `destroy_shell` partilham o resto). O compositor de teste ja aceita `wl_shm` (guarda o
  primeiro pixel do buffer de uma superficie), faltaria ler o buffer inteiro para verificar o desenho. Os testes de pixeis do X11
  (`tests/test_x11_window.c`, `examples/pixtest.c`) portam-se com pouca mudanca. Tamanho: 200 a 300 linhas mais o teste.
- **Web: o arrastar e a busca de ficheiros sem threads certas, e a colagem sem texto.** `pf_web_drop_*` (`src/backend_web.c`, o anel `g_drop_ring`) e o
  JS de `web/pf_web.js` (`FS.mkdir('/drop')`, `FS.writeFile`) assumem um so fio: o MEMFS e por fio, e numa build com `-sPROXY_TO_PTHREAD` o
  ficheiro escrito no fio do browser nao existe no fio do programa; o anel nao tem trava. Duas saidas: documentar o requisito de um so fio e falhar alto
  (`platform_web_fetch_file` e o arrastar devolvem um erro e um `Module.onFileError` quando `emscripten_is_main_runtime_thread()` for falso), ou
  mover o `FS.writeFile` para o fio do programa (`proxy_to_pthread` com `MAIN_THREAD_EM_ASM` ao contrario, ou `WORKERFS`/`PROXYFS`). O `paste` com imagens ou
  ficheiros (o ouvinte de `paste` de `window`: so le `text/plain`; sem texto chama `_pf_web_paste(0, mac)` e o conteudo fica como estava) podia
  levar `e.clipboardData.files` pelo mesmo caminho do arrastar (`/drop/...` e `EVENT_WINDOW_DROP`) e uma imagem PNG para o `clipboard_get_data(CLIPBOARD_PNG)`
  (hoje o web guarda so texto em `clipboard_mem.h`). Nao havia `emcc` no PATH nesta ronda (`/media/projectos/projects/emsdk` existe e o Chrome esta em
  `/usr/bin/google-chrome`): fazer `source emsdk_env.sh` e correr `tests/web/run_clip_web.js` com a pagina de `examples/clipboard_web.c` estendida.
  Tamanho: meio dia por causa das tres builds (sem threads, `-pthread`, `PROXY_TO_PTHREAD`).
