# Tarefa: injectar a composição do método de entrada (`window_inject_text_edit`)

Ramo `inject-text-edit` a partir do `main`. O merge no `main` faz-se depois da revisão.

## Para que serve
A API de injecção (`window_inject_*`, tarefa `TAREFA_fonte_de_eventos.md`) já conduz o rato, as teclas, o texto e as
largadas de uma janela em `INPUT_SOURCE_MANUAL`. Falta a composição de um método de entrada (`EVENT_TEXT_EDIT`): o
japonês, o chinês, os acentos compostos pelo ibus. Sem ela, o iGUI testa a composição construindo o evento à mão e
chamando o handler do adaptador, em vez de a fazer passar pela fila como as outras. Também serve ao animator por MCP.

## O que já existe (não é preciso procurar outra vez)
- As chamadas `window_inject_*` estão em `src/core.c` (commit `3060f2a`) e entram na fila por um caminho que marca o
  evento como manual; `window_begin_frame` entrega-as por ordem, antes dos eventos do sistema dessa frame.
- `EVENT_TEXT_EDIT` está em `include/platform.h:183`: `data.edit.text` é a composição em UTF-8 (cortada a 63 bytes),
  `data.edit.cursor` o cursor em bytes dentro dela; um texto vazio acaba a composição.
- A regra do texto desligado: com `window_text_input_stop` em efeito, `window_inject_char` e `window_inject_text`
  devolvem `false` e não entra nada.
- Os testes da injecção estão em `tests/test_input_source.c`; os casos de entrada nula em `tests/test_null_handles.c`.

## Pedido
1. Em `include/platform.h`, junto das outras:
   `PLATFORM_API bool window_inject_text_edit(PlatformWindow *w, const char *utf8, int cursor);`
   Põe um `EVENT_TEXT_EDIT` na fila, com o texto e o cursor dados. Documenta-a na lista das chamadas de injecção.
2. **Tudo ou nada**, devolve `false` e não põe nada na fila quando:
   - a janela está em `INPUT_SOURCE_SYSTEM`, ou é `NULL`;
   - o texto de entrada está desligado (`window_text_input_stop`);
   - `utf8` é `NULL`, não é UTF-8 válido, ou tem mais de 63 bytes;
   - `cursor` é negativo, maior do que o comprimento, ou cai no meio de uma sequência UTF-8.
   Um texto vazio (`""`, cursor 0) é válido: acaba a composição.
3. **Confirmar uma composição** é a sequência de um IME verdadeiro: `window_inject_text_edit(w, "", 0)` seguido de
   `window_inject_text(w, "日本")`. Não há uma chamada à parte. Escreve isto no comentário da função.
4. A troca de fonte (`window_set_input_source`) a meio de uma composição injectada acaba-a: entra um `EVENT_TEXT_EDIT`
   vazio, como já se faz com as teclas presas.
5. Nada muda nos backends: o Wayland continua sem protocolo de texto, o web sem método de entrada. A injecção funciona
   igual em todos, como as outras.

## Testes
- Em `tests/test_input_source.c`: a composição chega pela fila na ordem certa com as outras injecções (tecla, texto,
  composição, texto vazio, commit); o texto e o cursor chegam intactos (ASCII, acentos, japonês, emoji com
  modificador, exactamente 63 bytes); cada caso de recusa do ponto 2 devolve `false` e a fila fica vazia; a troca de
  fonte a meio acaba a composição; com o texto desligado não entra nada e com ele ligado de novo entra.
- Em `tests/test_null_handles.c`: a chamada com janela `NULL`.
- `tools/check.sh release asan wayland mingw` passa inteiro. Diz quais testes já falhavam antes, se algum.

## Regras
- C, sem dependências novas. Comentários curtos, em inglês.
- Sem pastas de build novas no repositório: o `tools/check.sh` usa o `ZP_BUILD_DIR` (por omissão em `/tmp`).
- Builds e testes com limite de memória: `systemd-run --user --scope -q -p MemoryMax=4G -p MemorySwapMax=0 nice -n 19 ...`.
- Nenhum teste abre janelas no ecrã do utilizador: o `check.sh` corre tudo pelo `tools/xvfb_run.sh`.
- Sem Co-Authored-By nem nenhuma atribuição a IA nos commits. `git add` só por nome de ficheiro. Push do ramo, sem merge.
- Relatório em português no fim deste ficheiro, numa secção "Relatório": o que mudou, os testes, o que ficou de fora.

## Relatório

### O que mudou
- `include/platform.h`: nova `window_inject_text_edit(w, utf8, cursor)`, documentada na lista das chamadas de injecção,
  com a nota de que confirmar uma composição é um `EVENT_TEXT_EDIT` vazio seguido de `window_inject_text`.
- `src/core.c`:
  - `window_inject_text_edit` valida a janela e a origem `INPUT_SOURCE_MANUAL`, o texto de entrada ligado, o UTF-8, o
    limite de 63 bytes e o cursor (0 a `strlen`, só entre codepoints) e põe um único `EVENT_TEXT_EDIT` na fila, tudo ou
    nada. Um texto vazio acaba a composição.
  - A entrega descarta um `EVENT_TEXT_EDIT` com o texto de entrada desligado, como já fazia com o `EVENT_CHAR`.
  - `window_set_input_source` termina com um `EVENT_TEXT_EDIT` vazio a composição que ainda estava na fila, além da já
    entregue que o `release_held` fechava.
- `README.md`: a nova chamada no exemplo da fonte de eventos.
- `tests/test_input_source.c`: ordem com as outras injecções (tecla, texto, composição, texto vazio e commit), texto e
  cursor intactos (ASCII, acentos, japonês, emoji com modificador, exactamente 63 bytes), todas as recusas com a fila
  vazia, texto desligado/ligado e a troca de fonte a meio de uma composição pendente e de uma entregue.
- `tests/test_null_handles.c`: a chamada com janela `NULL` e a respectiva linha na tabela.

### Testes
`tools/check.sh release asan wayland mingw` passou inteiro: release 49/49, asan 49/49, wayland 44 (2 skipped) e mingw
compilado e ligado com `-Wall -Wextra` sem avisos. Nenhum teste falhou, por isso não há falhas pré-existentes a
registar.

### O que ficou de fora
Nada dos pontos pedidos. Os backends não mudaram: o Wayland continua sem protocolo de texto e o web sem método de
entrada; a injecção funciona igual em todos, como as outras chamadas.
