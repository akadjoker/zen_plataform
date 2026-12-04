# Tarefa: a fonte dos eventos de entrada (sistema ou manual) e a API de injecção

Ramo `input-source` a partir do `main`. O merge no `main` faz-se depois da revisão.

## Para que serve
Um programa (o animator, por MCP) quer conduzir a sua própria janela: mexer o rato, clicar, escrever, rodar a roda e largar ficheiros. Tudo tem de passar pelo mesmo caminho dos eventos verdadeiros, para que o iGUI e as aplicações não mudem nada. Hoje os testes de UI usam o XTest em cima do Xvfb, que só existe no X11 e depende do tempo.

## O que já existe (não é preciso procurar outra vez)
- Todos os backends entregam cada evento ao `core_push_event` (`src/core.c:335`). É lá que se actualiza o `InputState` (botões, teclas, posição do rato e as transições pressed/released) e que o evento entra na fila da frame.
- O backend falso tem `fake_inject_event`, `fake_key`, `fake_key_text`, `fake_mouse_move`, `fake_mouse_button(_at)` e `fake_wheel` (`src/backend_fake.c:632` em diante, `src/backend_fake.h`). Nos testes, **fazem de rato e teclado do sistema**.
- O `InputState` já tem um campo `synth` (`src/core_internal.h:75`), que serve para o toque que gera eventos de rato. Não se confunde com o que se pede aqui.

## Pedido

### 1. A fonte dos eventos de entrada: um interruptor por janela
- Em `include/platform.h`:
  - `typedef enum { INPUT_SOURCE_SYSTEM, INPUT_SOURCE_MANUAL } InputSource;`
  - `PLATFORM_API void window_set_input_source(PlatformWindow *w, InputSource source);`
  - `PLATFORM_API InputSource window_get_input_source(PlatformWindow *w);`
- **Só uma fonte funciona de cada vez:**
  - em `SYSTEM` (a omissão), as chamadas `window_inject_*` não fazem nada e devolvem `false`;
  - em `MANUAL`, os eventos de **entrada** do sistema deitam-se fora: `EVENT_KEY`, `EVENT_CHAR`, `EVENT_TEXT_EDIT`, `EVENT_MOUSE_MOVE`, `EVENT_MOUSE_BUTTON`, `EVENT_MOUSE_WHEEL`, `EVENT_TOUCH`, `EVENT_WINDOW_DROP` e `EVENT_WINDOW_ENTER`. Não chegam ao estado nem à fila.
  - Os eventos da **janela** (fechar, redimensionar, mover, foco, minimizar, escala, superfície, gamepad) passam sempre, nas duas fontes.
- **O filtro fica no core, num só sítio**, e não em cada backend. Os backends continuam a chamar o `core_push_event` como hoje. A injecção entra por um caminho que diz que o evento é manual.
- **Na troca não fica nada preso:** ao mudar de fonte, os botões e as teclas que a fonte que sai deixou premidos soltam-se, com eventos de largar na fila (como já se faz na perda de foco). A posição do rato fica onde estava, até a fonte nova a mexer.
- **A perda de foco em `MANUAL`:** o evento de foco passa, mas **não solta** os botões e as teclas injectados, porque quem os carregou foi o programa e não o utilizador. Em `SYSTEM` fica como hoje.

### 2. A API de injecção (pública, em todos os backends, só no core)
Coordenadas em coordenadas de ecrã da janela, as mesmas do `EVENT_MOUSE_MOVE`. Cada função devolve `false` se a fonte não for `MANUAL` ou se os argumentos não servirem.
- `window_inject_mouse_move(w, x, y)`
- `window_inject_mouse_button(w, button, down)`, na posição actual do rato
- `window_inject_wheel(w, dx, dy)`
- `window_inject_key(w, key, down, mods)`: o `scancode` é o do backend quando ele o souber, ou então 0. Uma tecla de modificador (Shift, Ctrl, Alt, Super) actualiza o estado dos modificadores, como uma tecla verdadeira.
- `window_inject_char(w, codepoint)` e `window_inject_text(w, utf8)`, que dá um `EVENT_CHAR` por codepoint. Seguem as regras de «Text and shortcuts» do `platform.h`: uma tecla com Ctrl injectada não gera texto sozinha.
- `window_inject_drop(w, paths, count)`, com as mesmas regras de vida dos caminhos que o `EVENT_WINDOW_DROP` tem hoje (copiar).
- **Thread:** a da janela, como o resto da API. Diz isto no comentário.
- **Acordar:** um evento injectado faz o `platform_wait_events` voltar logo, e o `app_run_events` correr uma frame.
- **O estado de consulta** (`key_is_down`, `mouse_button_pressed`, a posição do rato...) reflecte os eventos injectados, exactamente como reflecte os verdadeiros: tudo passa pelo `core_push_event`.

### 3. Documentação
- Um bloco de comentário no `platform.h`, junto aos eventos, que explica as duas fontes, a troca, o foco e a thread, no estilo dos que lá estão.
- Uma secção curta no `README.md`.

## Provas
- Um teste novo com o backend falso (`tests/test_input_source.c`, por `add_fake_test`):
  - em `SYSTEM`, `window_inject_*` devolve `false` e não muda nada;
  - em `MANUAL`, o `fake_mouse_move`/`fake_key` (o sistema) não muda nada, e o `window_inject_*` muda o estado e a fila, com as transições pressed/released certas;
  - um evento de janela (resize, foco) passa nas duas fontes;
  - a troca de fonte com um botão e uma tecla premidos solta-os, com eventos;
  - a perda de foco em `MANUAL` não solta o botão injectado;
  - o `window_inject_text("aé€😀")` dá 4 `EVENT_CHAR` com os codepoints certos;
  - o `window_inject_drop` dá o `EVENT_WINDOW_DROP` com os caminhos;
  - o `platform_wait_events(5.0)` volta logo depois de uma injecção.
- A suite inteira verde em `build/` (X11). Se algum teste já falhava no `main` antes da mudança, diz qual e mostra que também falha no `main`. Exemplo conhecido: `test_core_edge_x11:1609`, o arrasto que sai da janela.
- O `build-wayland/` compila.

## Fora
- As ferramentas MCP no animator (`ui_move`, `ui_click`, `ui_key`, `ui_type`, `ui_wheel`, `ui_screenshot`): são outra tarefa, no animator, depois desta.
- Gamepads e toque injectados.

## Falhas encontradas
- O `scancode` de um evento injectado e sempre 0. O pedido diz «o do backend quando ele o souber, ou então 0», mas o `backend.h` nao tem nenhuma funcao que traduza um `KEY_*` para o codigo do sistema, e uma nova seria uma mudanca nos sete backends (fora de «so no core»). Fica 0; se for preciso, e uma tarefa a parte.

## Onde ficou
Ponto de partida (antes de mexer, `main` em 11775b0): `ctest -j4` em `build/` com o DISPLAY real (:0) falha 8 de 48 (test_io, test_clipboard_x11, test_x11_window, test_x11_lifecycle, test_core_edge_x11, test_input_x11, test_mouse_x11, test_wait_x11); com `tools/xvfb_run.sh ctest --test-dir build -j1` (Xvfb privado) falha so o test_io (3 verificacoes do modo do ficheiro, 0644/0600/0640), 47 de 48. O build-wayland compila.

1. A fonte dos eventos (feito): `InputSource`, `window_set_input_source` e `window_get_input_source` em `platform.h`. O filtro e o `dropped()` do `src/core.c`, usado pelo `core_push_event` e pelo `core_push_touch` (as duas entradas dos backends). O corpo antigo do `core_push_event` passou a `push_event`, sem filtro, que usam os eventos derivados (largar por perda de foco, toque do rato) e a injecao. O `window_begin_frame` guarda o instantaneo das arestas e esvazia a lista da frame, por isso o que a troca solta (teclas, botoes, dedos, composicao) e, mais tarde, o que se injecta, fica numa fila por janela que ele entrega antes dos eventos do sistema; o `platform_wait_events` volta logo enquanto ha fila. Na troca deita-se fora o que estava injectado e por entregar. A perda de foco em MANUAL nao solta nada. Linhas no `test_null_handles` para as duas funcoes. Provado so com um teste provisorio fora do repositorio; o `test_input_source.c` e o ponto 4.

2. A API de injecao (feito): os sete `window_inject_*` em `platform.h` e `src/core.c`, so no core, iguais em todos os backends. Cada um mete o evento na fila da janela (a do ponto 1); o `window_begin_frame` entrega-a por ordem antes dos eventos do sistema, por isso as arestas pressed/released e a posicao do rato sao as dos eventos verdadeiros. O botao do rato leva a posicao do rato no momento da entrega (depois dos movimentos que ficaram antes na fila). Devolvem `false` fora de MANUAL, com argumento invalido (botao ou tecla fora da gama, codepoint que nao e um escalar Unicode, UTF-8 mal formado, roda nao finita, caminhos a NULL ou contagem 0) ou com a fila cheia (4096; o texto cabe todo ou nao entra nada). O `window_inject_text` valida tudo antes de pôr o primeiro `EVENT_CHAR`. O `window_inject_char` e o texto devolvem `false` com o `window_text_input_stop` activo. O `scancode` do `window_inject_key` e sempre 0: o `backend.h` nao tem forma de o perguntar ao backend (ver Falhas encontradas). O `window_inject_drop` copia os caminhos num bloco so, que a janela guarda ate a proxima entrega de um drop e liberta no `window_destroy` (tal como os caminhos de um drop verdadeiro, dois drops na mesma frame acabam com os do primeiro). Linhas no `test_null_handles` para as sete. O ponto 4 traz o teste novo.

3. A documentacao (feito): o bloco de comentario em `platform.h` logo a seguir ao `Event` (as duas fontes, o que se deita fora, a troca, o foco, a thread, o acordar, a fila e as regras de cada chamada) no lugar dos comentarios curtos dos pontos anteriores, e a seccao «Input source: driving a window from the program» no `README.md`, a seguir a «Event queue».

4. Os testes (feito): `tests/test_input_source.c`, registado com `add_fake_test` (228 verificacoes, sem display; passa tambem com ASan e UBSan). O fake faz de sistema (`fake_key`, `fake_mouse_move`, `fake_text_edit`, `fake_real_touch`, ...). Cobre: SYSTEM (todas as `window_inject_*` devolvem `false` e nada muda; o sistema continua a funcionar); MANUAL deita fora as nove especies de evento do sistema (estado e lista); rato, roda, teclas, modificadores, texto («a», «é», «€», o emoji dao 4 `EVENT_CHAR` com os codepoints certos), com as arestas pressed/released certas e o botao na posicao do rato; UTF-8 e argumentos invalidos; limite da fila (4096, texto inteiro ou nada); o hook e a emulacao de toque do rato; eventos de janela (resize, foco, fecho) nas duas fontes; a troca solta tecla, modificador, botoes, composicao e dedo, com eventos, nos dois sentidos, e deita fora o que estava injectado e por entregar; a perda de foco em MANUAL nao solta e em SYSTEM solta como antes; o drop copia os caminhos, que vivem ate ao drop seguinte, e nada fica por libertar; o `platform_wait_events(5.0)` volta em menos de 50 ms depois de cada especie de injecao, e o `app_run_events` corre uma frame para ela (e nao so no prazo de 3 s que o teste pede). Mutacoes feitas a mao no core (filtro, regra do foco, acordar, largar na troca, descartar a fila) fazem o teste falhar.

Resultados finais (ramo `input-source`, mesma maquina que o ponto de partida):
- `tools/xvfb_run.sh ctest --test-dir build -j1`: 48 de 49 passam; falha so o test_io (as mesmas 3 verificacoes do modo do ficheiro de antes: `/media/projectos` e um fuseblk que ignora o chmod).
- `ctest -j4` no DISPLAY real: 7 de 49 falham (test_io e seis testes X11: clipboard_x11, x11_lifecycle, core_edge_x11, input_x11, mouse_x11, wait_x11), todos entre os que ja falhavam antes de mexer (la 8 de 48, com o test_x11_window; os testes X11 escrevem com o XTest na sessao em uso e variam de corrida para corrida). Os mesmos passam no Xvfb.
- `tests/run_x11_isolated.sh` (gnome-shell sem cabeca, com e sem ibus) em test_input_x11, test_x11_window, test_mouse_x11, test_core_edge_x11, test_wait_x11, test_drop_x11, test_multiwindow_x11, test_x11_lifecycle e test_clipboard_x11: tudo verde menos o test_core_edge_x11:1609 (o arrasto que sai da janela), o conhecido: corrido no `main` (11775b0) com o mesmo script falha igual, nas duas variantes de input method.
- `cmake --build build-wayland -j8`: compila. `tools/check.sh mingw`: passa sem avisos. `tools/check.sh asan` (ASan + UBSan, numa pasta fora do repositorio, onde o chmod funciona): 49 de 49, o test_io incluido.
