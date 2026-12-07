# GUI (fase 7)

A fase 7 traz janelas Windows para o Wayland. Ela tem quatro partes:

- **7a** ✅: fundação.
- **7b** ✅: o que o Qt usa: popups, filhos com recorte e mouse, moldura/DWM, clipboard, cursores, ícones, monitores, props, hooks e janelas layered.
- **7c**: `opengl32` sobre EGL, um app Qt real, DPI e subsurfaces.
- **7d**: controles padrão, diálogos de template, menus completos e API de recursos.

Este documento descreve a 7a e, no fim, o que a 7b acrescentou.

## Camadas

```
 programa Windows
   user32.dll (PE)   classes, CreateWindow, mensagens, DefWindowProc, BeginPaint, DrawText, wsprintf
   gdi32.dll  (PE)   objetos GDI (handles por processo), DCs, desenho BGRX, bitmaps, fontes
        | NtUser* / NtGdiWb* (spec/ntsvc.spec, serviços 62-95)
 winbridge (host)
   src/wbcore/window.c   o "win32k": classes e árvore de janelas
              win_core.c      estado, driver, z-order, regiões visíveis, filas
              win_surface.c   superfícies, present, BeginPaint/EndPaint
              win_input.c     eventos do display: configure, ponteiro, teclado, foco
              win_message.c   post/send/get, timers
              win_state.c     foco/ativação/captura, métricas, texto, clipboard
        | dlopen na primeira janela mostrada ou no primeiro pedido de texto
   winbridge-gui.so      src/gui/wayland.c (xdg_toplevel, wl_shm, ponteiro, teclado xkb)
                         src/gui/text.c    (fontconfig + FreeType)
```

Programas de console nunca carregam libwayland nem FreeType.

### Como os papéis se dividem

O host faz o papel do `win32k.sys`. Os procedimentos de janela rodam no lado PE:

- O host guarda o estado: classes, janelas, filas e pixels.
- O `user32` chama o `WndProc`, como no Windows.

## Mensagens

- **Fila por thread.** A ordem de retirada é a do Windows: mensagens enviadas, depois as postadas e as de input (por ordem de chegada), depois `WM_QUIT`, `WM_PAINT` e por fim `WM_TIMER`.
- **`SendMessage` entre threads.** O `NtUserSendMessage` devolve um destes resultados:
  - LOCAL: o `user32` chama o proc direto.
  - INCOMING: chegou um send de outra thread enquanto esta esperava. A thread despacha a mensagem, responde com `NtUserReplyMessage` e continua esperando.
  - DONE: o resultado chegou.

  O `GetMessage` também despacha as mensagens enviadas antes de retornar.
- **Unicode por dentro.** Todo o tráfego no host é UTF-16:
  - O `user32` registra no `wininfo` quais janelas são ANSI e converte W↔A nos pontos que importam: `WM_NCCREATE`/`WM_CREATE` (CREATESTRUCT), `WM_SETTEXT`, `WM_GETTEXT` e as mensagens de caractere.
  - `IsWindowUnicode` reflete a classe, ou o último `SetWindowLongPtr(GWLP_WNDPROC)` W ou A.
- **Espera.** `MsgWaitForMultipleObjectsEx` espera o evento da fila (`WB_TS_QUEUE_EVENT`) junto com os handles do chamador. O timeout é limitado pelo próximo timer (`WB_TS_NEXT_TIMER`), então timers acordam a espera.
- **Timers.** `SetTimer`/`KillTimer` funcionam com janela ou sem janela (id gerado). Com `TIMERPROC`, quem chama o proc é o `DispatchMessage`.

## Criação e destruição

### CreateWindowEx

Manda a mesma sequência do Windows:

1. `WM_GETMINMAXINFO`
2. `WM_NCCREATE`
3. `WM_NCCALCSIZE`
4. `WM_CREATE`
5. `WM_SIZE`
6. `WM_MOVE`
7. `ShowWindow`, se havia `WS_VISIBLE`.

### DestroyWindow

1. `WM_DESTROY`, de cima para baixo.
2. Destruição dos filhos e das janelas possuídas (owned).
3. `WM_NCDESTROY`.
4. Remoção no host.

## Pintura

- **Regiões de update.** `InvalidateRect`/`ValidateRect` acumulam a região de update de cada janela. `WM_PAINT` é sintetizado quando não há outra mensagem.
- **BeginPaint.** Devolve um DC da janela recortado ao `rcPaint`. Antes, manda `WM_ERASEBKGND` se `fErase` estiver ligado; o `DefWindowProc` pinta com o brush da classe.
- **EndPaint.** Faz flush da superfície.
- **Superfície.** Cada top-level tem uma superfície BGRX em memória compartilhada deste processo (`NtUserGetSurface`). Os DCs de janela do `gdi32` desenham direto nela e somam ao retângulo sujo. O `NtUserFlushSurface` copia esse retângulo para o buffer `wl_shm` (XRGB8888) e faz `damage` + `commit`.
- **Formato de pixel.** É o do GDI do Windows: BGRX com o byte alto 0, tanto nos DIBs quanto em `GetPixel`/`SetPixel`.

## gdi32

- **Objetos.** Ficam numa tabela de handles por processo, dentro da DLL: pens, brushes sólidos, fontes, bitmaps (DDB e DIB section), regiões retangulares e DCs (de janela e de memória).
- **Desenho.** `PatBlt`, `BitBlt`/`StretchBlt` com ROPs comuns, `MoveTo`/`LineTo`, `Rectangle`, `Ellipse`, `Polygon`/`Polyline`, `SetPixel`/`GetPixel`, `SetDIBits`/`GetDIBits`/`StretchDIBits`.
- **Estado do DC.** `Save`/`RestoreDC`, origem de viewport e janela, clipping retangular.
- **Texto.** O host rasteriza: `NtGdiWbFontMetrics`, `NtGdiWbTextExtent`, `NtGdiWbTextRender`.
  - O `gdi32` recebe bitmaps de cobertura e compõe com a cor do texto.
  - Respeita `SetBkMode`/`SetBkColor`/`SetTextAlign`.
  - Os nomes genéricos (`MS Shell Dlg`, `Segoe UI`, `Arial`…) viram famílias do fontconfig.

## Input

O driver Wayland roda uma thread de eventos que entrega input ao host:

- **Ponteiro.** Vira `WM_MOUSEMOVE`, `WM_[LRM]BUTTON(DOWN|UP|DBLCLK)` e `WM_MOUSEWHEEL`, com a captura (`SetCapture`) respeitada.
- **Teclado.**
  - O keymap xkb vem do compositor. Os códigos evdev viram VK do Windows.
  - O host mantém o estado das teclas (`GetKeyState`, `GetAsyncKeyState`, `GetKeyboardState`).
  - Cada tecla gera `WM_KEYDOWN`/`WM_KEYUP` (`WM_SYSKEY*` com Alt). O `TranslateMessage` gera `WM_CHAR` a partir do UTF-32 do xkb.
  - O auto-repeat roda num timerfd no driver, com a taxa e o atraso informados pelo compositor.
  - Shift, Ctrl, Alt (e AltGr) e Win seguem também o `wl_keyboard.modifiers` do compositor. O Hyprland informa modificadores sem eventos de tecla para eles (`sendshortcut`, teclas já seguras quando o foco entra, o que é comum com foco seguindo o mouse), e a perda de foco zera o estado das teclas; sem isso, um Ctrl+Shift+F2 chegava ao Qt sem Ctrl e Shift.
- **Janela.** O `configure` do `xdg_toplevel` vira `SetWindowPos` (`WM_SIZE`) e ativação (`WM_ACTIVATE`, foco). O `close` vira `WM_SYSCOMMAND(SC_CLOSE)`, que vira `WM_CLOSE`.
- **Ponteiro travado e raw input.** Com o cursor escondido e um botão apertado (a câmera do Roblox Studio com o botão direito), ou com `ClipCursor`, o driver trava o ponteiro (`zwp_pointer_constraints_v1`) e o cursor virtual anda pelo movimento relativo acelerado, em pixels da janela. O raw input (`WM_INPUT`, `RegisterRawInputDevices`) recebe o movimento **sem aceleração** (`dx_unaccel` do `zwp_relative_pointer_v1`) e sem escala, como as contagens do dispositivo no Windows. Antes ele recebia o acelerado: movimentos lentos viravam passos de 0/1 pixel e os rápidos eram amplificados.
- **`SetCursorPos` com o cursor virtual.** O programa recentra o cursor a partir da última posição que viu (`GetCursorPos` ou o `WM_MOUSEMOVE` retirado da fila, guardada em `cursor_seen`), mas o movimento relativo continua chegando pela thread do driver. Com o ponteiro travado, o `SetCursorPos` mantém o que andou desde essa leitura e desloca os `WM_MOUSEMOVE` ainda não lidos junto com o cursor. Sem isso, arrastos lentos perdiam passos (o Roblox Studio na edição não usa raw input: a câmera do botão direito lê o cursor e recentra).
- **`WM_MOUSEMOVE` se junta também por cima de mensagens postadas.** No Windows a entrada fica numa fila própria, então um `PostMessage` entre dois movimentos não deixa uma posição velha para trás. Aqui a fila é uma só: o movimento novo atualiza o `WM_MOUSEMOVE` não lido mesmo com mensagens postadas depois dele, e só para em outra entrada (teclado, botões, raw input) ou numa mensagem interna. O Roblox Studio posta `WM_USER` o tempo todo; com dois `WM_MOUSEMOVE` na fila, o mais velho era lido depois do recentro e puxava a câmera para trás.
- **`WB_CURSOR_TRACE=1`** registra cada movimento relativo, `GetCursorPos`, `SetCursorPos` e `WM_MOUSEMOVE` retirado da fila, com o tempo em µs (linhas `[cur]`).
- **Ativação.** `ShowWindow` de um top-level novo o torna a janela ativa, menos com `SW_SHOWNA`/`SW_SHOWNOACTIVATE` ou `WS_EX_NOACTIVATE`. O Qt põe esse estilo nas janelas que não recebem foco (tooltips, overlays de plugin do Roblox Studio). O estado da aplicação no Qt segue a janela ativa, e o Studio reduz a renderização quando a aplicação fica inativa. Com `WB_DEBUG`, cada troca de janela ativa e de foco de teclado do compositor vai para o stderr.

## Limites da 7a

Os itens marcados com (7b) foram resolvidos na 7b; veja a seção seguinte.


- (7b) **Sem área não-cliente.** O compositor desenha a moldura, ou ninguém desenha; client = window e `AdjustWindowRect` não muda o retângulo.
- (7b) **Janelas filhas.** Desenham na superfície do top-level sem recorte contra as irmãs e não recebem mouse próprio. Isso fica para a 7b.
- (7b) **Regiões são retângulos** (bounding box).
- **Fixos:** DPI fixo em 96 (resolvido na 7c-4). Cursores e ícones eram placeholders (7b).
- **`MessageBox`** escreve no stderr e devolve o primeiro botão; os diálogos reais chegam na 7d.
- (7b) **`SetParent`** é stub.

## 7b: o que o Qt usa

O Qt desenha tudo sozinho: o que ele pede ao Windows é janela, recorte, mouse, moldura, cursor, clipboard e monitor. A 7b entrega isso.

### Janelas

- **Filhos com recorte.** O host calcula a região visível de cada janela (recortada pelos pais e pelas irmãs acima, em bandas y-x de `include/wb/rgnops.h`) e entrega a lista de retângulos ao DC. Filhos recebem mouse próprio: o host roteia o ponteiro para a janela mais funda sob ele.
- **Popups.** Um `WS_POPUP` com dono e sem caption vira `xdg_popup` posicionado em relação à superfície do dono (Wayland não dá posição absoluta). O `popup_done` do compositor esconde a janela.
- **Z-order e parentesco.** `GetWindow`, `GetTopWindow`, `SetParent` real, `EnumChildWindows`, `EnumWindows`, `FindWindowEx`. `SetWindowPos` respeita `SWP_NOZORDER`.
- **Hit-test e área não-cliente.** O `user32` manda `WM_NCHITTEST` antes de cada mensagem de mouse. `HTTRANSPARENT` passa adiante; qualquer coisa fora de `HTCLIENT` vira `WM_NC*` em coordenadas de tela. O `DefWindowProc` trata:
  - `HTCAPTION` e bordas: move/resize interativo do compositor (`xdg_toplevel.move`/`resize`)
  - duplo clique no caption: maximiza/restaura
  - `HTMINBUTTON`/`HTMAXBUTTON`/`HTCLOSE`: o `WM_SYSCOMMAND` correspondente
  - `WM_SETCURSOR`: cursor da classe no cliente, setas de resize nas bordas
- **Moldura própria.** App com `WS_CAPTION` que responde `WM_NCCALCSIZE` sem chamar o `DefWindowProc` (o caso do Qt com frameless e do Electron) ganha `NtUserWbSetFrame`: o compositor não desenha decoração e o app faz o hit-test.
- **Layered.** `SetLayeredWindowAttributes` e `UpdateLayeredWindow` (alfa pré-multiplicado na superfície).
- **Outros.** Props (`SetProp`/`GetProp`/`EnumPropsEx`), hooks `WH_GETMESSAGE`, `TrackMouseEvent`, `Get/SetWindowPlacement`, `FlashWindowEx`, menus como stubs (handles falsos) até a 7d.

### Cursores e ícones

- Objetos do `user32`. Um cursor é um nome de tema (`left_ptr`, `xterm`…, para os `IDC_*`) ou pixels ARGB pré-multiplicados.
- `CreateIconIndirect`, `CreateIconFromResourceEx` (DIB de 1 a 32 bpp com máscara AND), `CreateCursor`, `GetIconInfo`, `CopyImage`, `DrawIconEx`, `LoadImage` de `.ico`/`.cur` em arquivo. Recursos de PE chegam na 7d.
- `SetCursor` manda o cursor ao host só quando muda.

### Clipboard e monitores

- **Clipboard.** `wl_data_device`, só texto (UTF-8). O `user32` guarda os formatos do processo e sintetiza `CF_TEXT`/`CF_OEMTEXT`/`CF_UNICODETEXT` entre si. `RegisterClipboardFormat` e listeners funcionam.
- **Monitores.** Um monitor (`0x10001`) com o tamanho, a taxa e o nome reais da saída Wayland mais rápida entre as que estão ligadas (é a taxa que os programas usam como limite de quadros): `MonitorFromWindow/Point/Rect`, `GetMonitorInfo`, `EnumDisplayMonitors`, `EnumDisplaySettings`, `EnumDisplayDevices`. Todas as `wl_output` são acompanhadas, não só a primeira do registry.

### gdi32

- **Regiões de verdade.** Listas de retângulos em bandas: `CombineRgn` (AND/OR/XOR/DIFF/COPY), elípticas e arredondadas, `GetRegionData`/`ExtCreateRegion`, `FillRgn`/`FrameRgn`/`InvertRgn`.
- **Clip em lista.** Região visível da janela, área de pintura e clip do usuário se combinam numa lista por chamada de desenho (64 retângulos na pilha; listas maiores ficam num buffer do DC); tudo (preenchimento, linhas, blits, texto) percorre a lista. `GetPixel` fora do clip devolve `CLR_INVALID`, como no Windows.
- **Polígonos.** Conversão por scanline com `ALTERNATE` e `WINDING` (`SetPolyFillMode`), `PolyPolygon`, `PolyPolyline`, `PolyBezier(To)` achatadas. `RoundRect` e `Ellipse` dividem a mesma rotina de cantos elípticos.
- **Paths.** `BeginPath`…`EndPath` gravam linhas, polígonos, retângulos e elipses; `FillPath`, `StrokePath`, `StrokeAndFillPath`, `SelectClipPath`, `PathToRegion`, `GetPath`.
- **World transform.** `SetGraphicsMode(GM_ADVANCED)`, `Set/Get/ModifyWorldTransform`. Por ora só a translação é aplicada; escala fica guardada.
- **Impressão.** `StartDoc` e afins falham como num sistema sem spooler.
- **DIB sections bottom-up** (`biHeight > 0`) desenham na ordem certa: a view de pixels usa stride negativo.
- **Privadas.** `WbGdiBitmapBits` e `WbGdiBlendBits` servem ao `user32` (ícones e janelas layered).

### `dwmapi` e `uxtheme`

- `dwmapi`: composição sempre ligada; `DwmExtendFrameIntoClientArea`, `DwmSetWindowAttribute` e blur são aceitos e ignorados; `DWMWA_EXTENDED_FRAME_BOUNDS` devolve o retângulo da janela.
- `uxtheme`: temas inativos, então o Qt e os controles caem no desenho clássico; `GetThemeSysFont` devolve Segoe UI 9 pt.

### Apresentação sem flicker

- `ShowWindow` repassa o comando ao host: maximizar, minimizar e restaurar viram `xdg_toplevel` set_maximized/set_minimized/unset. Minimizar marca `WS_MINIMIZE` (o Wayland não avisa); o próximo configure limpa.
- Cada `EndPaint` presenta, mas o host segura o frame enquanto algum filho visível da mesma top-level ainda espera `WM_PAINT`: o último `EndPaint` da árvore é quem presenta. Assim o fundo do pai não pisca por cima dos filhos no resize. Um app que nunca pinta aparece depois de 100 ms.
- O driver só manda `ack_configure` junto com o primeiro buffer do tamanho novo (ou quando o host avisa que aplicou, `configured`), não quando o configure chega. Frames antigos não carregam o tamanho velho para o estado novo.
- No WSLg, puxar a borda esquerda ainda mostra uma faixa transparente e depois preta antes do frame novo. O resize é feito pelo Windows (RAIL), e apps nativos como o `weston-terminal` mostram o mesmo; em compositores Linux não acontece.

### Limites da 7b

- World transform só com translação; sem escala nem rotação.
- Clipboard só texto; sem imagens nem drag and drop.
- Um monitor; DPI fixo em 96 (DPI resolvido na 7c-4).
- Menus, diálogos de template, controles padrão e recursos: 7d.

## 7c: Qt real (Roblox Studio)

A 7c roda o Qt 5.15 que vem com o Studio, sem toolchain MSVC: os testes em C chamam as DLLs pelos nomes mangled.

- **7c-1.** O inventário (`tools/missing_imports.py`) e as DLLs mínimas que o Qt importa ([compat/minidlls.md](compat/minidlls.md)).
- **7c-2.** O CRT MSVC do Studio (`ucrtbase`, `vcruntime140`, `msvcp140`) e o `__CxxFrameHandler4` (`tests/qt_core.c`).
- **7c-3.** Qt Widgets com o plugin `qwindows` e o estilo `qwindowsvistastyle` de `Plugins/Qt5` (`tests/qt_hello.c`).
  - Um `QWidget` top-level com `QPushButton` e `QLineEdit` vira um HWND real. Os filhos não são nativos: o Qt desenha tudo no top-level.
  - Um clique postado (`WM_LBUTTONDOWN`/`UP`) alterna o botão.
  - Teclas postadas (`WM_KEYDOWN`) viram texto no `QLineEdit`.
- **O que a 7c-3 trouxe para o user32.**
  - **`TranslateMessage` de teclas postadas.** O host guarda toda tecla do driver, mesmo as sem caractere. Uma tecla que não veio do driver (`PostMessage`) ganha o `WM_CHAR` do layout US a partir do `GetKeyboardState`, como no Windows.
  - **`SPI_GETNONCLIENTMETRICS`, `SPI_GETICONMETRICS` e `SPI_GETICONTITLELOGFONT`**, em W e A, com os valores do Windows 10 a 96 DPI: Segoe UI 9 pt e tamanhos coerentes com `GetSystemMetrics`. Sem eles, o Qt montava fontes com tamanho 0.
  - **`BeginDeferWindowPos`/`DeferWindowPos`/`EndDeferWindowPos`**, usados pelo Qtitan.
- **No uxtheme:** `GetThemeBackgroundRegion`, `GetThemePropertyOrigin`, `GetThemeTransitionDuration` e o ordinal 47 (`DrawThemeBackgroundEx`). Os temas seguem inativos (`IsThemeActive` = FALSE), então o estilo Vista do Qt desenha como o estilo clássico.
- **Referência.** A saída esperada de `qt_core` e `qt_hello` foi gravada rodando o mesmo `.exe` no Windows nativo, com `WBTEST_STUDIO` apontando para a pasta do Studio.
- **DirectWrite.** Na 7c o Qt não achava o `dwrite.dll` e caía no motor de fontes GDI. Desde a fase 10 o `dwrite.dll` existe (ver "DirectWrite (fase 10)" abaixo).

### 7c-4: DPI

O Studio declara `PerMonitorV2` no manifesto. A awareness do processo fica no host (`src/wbcore/win_dpi.c`, serviço `NtUserWbDpi`); o user32 só traduz a API.

- **Escalas em 120 avos**, como no `wp_fractional_scale_v1`: 120 = 100 %, 180 = 150 %. DPI = 96 × escala / 120.
- **Awareness**, definida uma vez (manifesto, `SetProcessDpiAwarenessContext`, `SetProcessDPIAware`, `SetProcessDpiAwareness` do shcore; a segunda tentativa dá `ERROR_ACCESS_DENIED`/`E_ACCESSDENIED`):
  - *unaware*: tudo a 96 DPI. A tela aparece em pixels de 96 DPI (1920x1080 a 150 % vira 1280x720) e o compositor estica a janela, como o Windows estica o bitmap.
  - *system*: tudo no DPI do sistema, a escala da saída principal travada na primeira consulta.
  - *per monitor* (v1 e v2): cada top-level no DPI da sua saída. Na troca de escala, v2 recebe `WM_GETDPISCALEDSIZE` e todos recebem `WM_DPICHANGED` com o retângulo sugerido (canto superior esquerdo fixo, tamanho escalado). As mensagens vão como notificações assíncronas, então o tamanho devolvido pelo `WM_GETDPISCALEDSIZE` não muda o retângulo sugerido.
- **Manifesto.** No attach do user32, `<dpiAwareness>` (lista separada por vírgulas, vale o primeiro valor conhecido) e, se ele faltar, `<dpiAware>` (`true`, `true/pm`, `per monitor`), lidos do `RT_MANIFEST` 1 do exe. Para isso vieram `LdrFindResource_U`/`LdrAccessResource` no ntdll e `FindResource`/`LoadResource`/`LockResource`/`SizeofResource` no kernel32.
- **Contextos.** Entram os pseudo-handles documentados (-1 a -5); `Get*DpiAwarenessContext` devolve os valores reais do Windows 10 (`0x6010`, `dpi << 8 | 0x11`, `0x12`, `0x22`, `0x40006010`). O contexto por thread só é guardado, não muda o comportamento.
- **Métricas.** `GetSystemMetrics` escala no DPI do sistema as métricas que dependem de DPI (barras de rolagem, legenda, menu, ícones, bordas); `GetSystemMetricsForDpi` e `SystemParametersInfoForDpi` em qualquer DPI. `SPI_GETNONCLIENTMETRICS` segue o DPI do sistema (Segoe UI -18 a 144 DPI). `GetDeviceCaps(LOGPIXELSX/Y)` = DPI do sistema. No shcore, `GetDpiForMonitor` (efetivo para todos os tipos) e `GetScaleFactorForMonitor`.
- **Driver (`WB_GUI_VERSION` 5).** Cada `present` leva a escala de renderização da janela. Com `wp_viewporter` o buffer é mostrado em tamanho × 120 / escala unidades de superfície; sem ele, só escalas inteiras (`wl_surface.set_buffer_scale`). Ponteiro, configure e popups são convertidos para os pixels da janela no driver. A escala preferida vem do `wp_fractional_scale_v1` (ou da escala inteira da saída, no `wl_surface.enter`) e chega ao host pelo callback `scale`, que dispara o `WM_DPICHANGED`.
- **Limites.** Uma saída só: `GetDpiForMonitor` usa a principal, e um app *system aware* que pergunta antes da primeira janela pega a escala inteira da saída (o `wp_fractional_scale_v1` só fala depois que a superfície aparece). Popups usam a escala da saída principal. O WSLg tem `wp_viewporter` mas não `wp_fractional_scale_v1` e roda a 100 %, então o caminho escalado só foi exercitado sem display (`dpi_basic`).

### 7c-5: `opengl32` sobre EGL

O `opengl32.dll` é uma DLL PE própria (`dlls/opengl32/`). O GL roda no host, no EGL do sistema, carregado só quando o programa usa GL.

- **Thunk PE → host (`NtWbUnixCall`).** Serviço genérico `NtWbUnixCall(lib, func, params)`, número 112, declarado em `include/wb/glinfo.h`. É o caminho único de código PE até bibliotecas nativas e será reusado pelo Vulkan na fase 8:
  - `WB_UNIX_GL`: as funções GL, direto para o driver (`winbridge-gui.so`, `src/gui/egl.c`), sem lock.
  - `WB_UNIX_WGL`: o lado janela do WGL, no host (`src/wbcore/win_gl.c`).
  - `WB_UNIX_EGL`: só host → driver.
- **Funções geradas.** `tools/gl_spec.py` tira dos headers do Mesa (`gl.h`, `glext.h`) o `spec/gl.spec`: 2971 funções, das quais 330 (GL 1.0/1.1) são exportadas. `tools/gen_gl.py` gera três arquivos no build:
  - `gl_thunks.c` (PE): cada função empacota os argumentos em slots de 64 bits por tipo (inteiros, `float`, `double`, ponteiro) e chama o host. O resultado volta no slot seguinte. Também gera a tabela ordenada que o `wglGetProcAddress` usa.
  - `gl_host.c` (driver): um wrapper por assinatura distinta (460) que desempacota e chama a função nativa. O compilador de cada lado cuida da ABI (Windows x64 no thunk, System V no wrapper).
  - `opengl32_gl.def`: os exports.
  As entradas são resolvidas sob demanda com `eglGetProcAddress`. Funções que recebem callback (`glDebugMessageCallback` & cia.) não fazem nada, porque o host receberia uma função com ABI Windows.
- **EGL.** `EGL_KHR_no_config_context` (qualquer contexto vale em qualquer janela, como pixel formats iguais no WGL). O framebuffer padrão de cada janela nasce no primeiro `wglMakeCurrent`. Sem display, é um pbuffer do tamanho da área cliente na plataforma surfaceless do Mesa; com display, um `wl_subsurface` (7c-6).
- **`SwapBuffers` em pbuffer.** Lê o pbuffer com `glReadPixels` (BGRA, linhas invertidas para top-down), preservando o estado de pack, o PBO, o read framebuffer e o read buffer do app. Copia o resultado para os pixels do top-level, na posição da janela (filhos também), e apresenta como qualquer quadro.
- **WGL.**
  - Cinco pixel formats RGBA8:
    1. D24S8, double buffer
    2. D24S8, single buffer
    3. sem depth, double buffer
    4. D16, double buffer
    5. D24S8, 4× MSAA (só o `wglChoosePixelFormatARB` escolhe)
  - O formato é por janela, no host, e não muda depois de definido.
  - Os `HGLRC` vêm de uma tabela do host; o contexto e o DC corrente são por thread.
  - `wglGetProcAddress` devolve NULL sem contexto corrente, como no Windows.
  - Extensões: `WGL_ARB_extensions_string`, `WGL_EXT_extensions_string`, `WGL_ARB_create_context(_profile)` (core por padrão a partir do 3.2), `WGL_ARB_pixel_format`, `WGL_ARB_multisample` e `WGL_EXT_swap_control` (vsync só com `WB_GL_VSYNC=1`, ver 7c-6).
  - `wglShareLists` recria o contexto de destino no grupo do de origem.
  - O gdi32 (`ChoosePixelFormat`, `DescribePixelFormat`, `SetPixelFormat`, `GetPixelFormat`, `SwapBuffers`) carrega o `opengl32` e chama os `wgl*`, como no Windows.
  - `WindowFromDC` passou a funcionar (export privado `WbGdiDCWindow`).
- **Driver (`WB_GUI_VERSION` 6).** Ganhou `unix_call`.
- **Limites.**
  - Cada chamada GL passa pelo gate de serviço: o custo é baixo, mas não zero.
  - Sem display, a leitura do pbuffer custa uma cópia por quadro.
  - `wglUseFont*`, overlays e `wglCopyContext` não existem.

### 7c-6: janelas GL como `wl_subsurface`, resize sincronizado

Com display, o EGL usa a plataforma Wayland sobre o próprio `wl_display` do driver, e cada janela GL (top-level ou filha) vira um `wl_subsurface` do seu top-level com um `wl_egl_window`. O `eglSwapBuffers` apresenta direto, sem cópia. Sem display, ou com `WB_GL_READBACK=1`, fica o pbuffer da 7c-5.

- **Subsurface** (`wb_wl_sub_*` em `src/gui/wayland.c`):
  - modo sincronizado: o quadro GL só aparece no próximo commit do top-level;
  - região de input vazia: mouse e teclado continuam no top-level, que já roteia para os HWND filhos;
  - região opaca (configs sem alpha têm preferência, `EGL_EXT_present_opaque` quando existe);
  - posição e recorte pelo `wp_viewporter`, na escala do top-level: a parte fora da área cliente do pai é cortada; sem nada visível, o subsurface sai da tela.
- **Resize atômico.** Uma janela que muda de lugar ou tamanho (`SetWindowPos`) marca as janelas GL como desatualizadas. A thread com contexto corrente acerta o framebuffer na hora se foi ela que mudou o tamanho (o `MoveWindow` do filho no `WM_SIZE`), ou então no próximo `GetMessage`/`PeekMessage`, `SwapBuffers` ou `wglMakeCurrent`. Assim, o primeiro quadro desenhado depois do `WM_SIZE` já tem o tamanho novo:
  - o subsurface só muda de tamanho e lugar (`wl_egl_window_resize` + viewport), sem recriar a superfície EGL;
  - enquanto esse quadro não sai, o top-level segura o próprio present (no máximo 100 ms, `gl_waiting`);
  - depois do swap, o driver faz commit do top-level só se o tamanho apresentado dele já é o do quadro. Senão, o próximo present do top-level leva o estado do subsurface junto. Pai e filho mudam de tamanho no mesmo quadro do compositor.
- **DCs que duram.** Programas GL guardam o DC da janela para sempre (`CS_OWNDC`). O `wb_surface` ganhou um contador `layout`, que o host incrementa a cada mudança de posição, tamanho, visibilidade ou pai. Um DC de janela relê origem e região visível quando o contador muda. Antes, um DC guardado continuava recortado no tamanho da janela da hora do `GetDC`.
- **Vsync.** O intervalo do `wglSwapIntervalEXT` vai para o host, por janela, mas só é aplicado com `WB_GL_VSYNC=1`. O padrão é 0, porque o Mesa espera o frame callback sem timeout e uma janela escondida travaria o `SwapBuffers`.
- **Limites.**
  - Com subsurface, os pixels GL não passam pelos pixels GDI da janela: `GetPixel`, `BitBlt` de um DC de janela e `PrintWindow` não enxergam o quadro GL (no Windows enxergam). Quem precisar disso pode usar `WB_GL_READBACK=1`.
  - Uma janela GL coberta por uma irmã fica por cima dela: subsurfaces não recortam por z-order de HWND.
  - Debaixo de cada subsurface posicionado, o buffer GDI do top-level é transparente (ARGB com alpha 0 no retângulo coberto). O GDI que ficou ali nunca é repintado, e um compositor que desenha janelas translúcidas (opacidade do Hyprland) o mostrava através do quadro Vulkan/GL: linhas brancas e retângulos escuros atrás dos diálogos do Roblox Studio.
  - O WSLg só foi exercitado com demo e captura do log (plataforma Wayland, 60 resizes sem travar). A conferência pixel a pixel no compositor fica para o CachyOS.
  - `QOpenGLContext` do Qt não foi exercitado: o Studio desenha o viewport em D3D11, que vem na fase 8.

## 9c: Studio de ponta a ponta

- Popup reaproveitado (menus do Qt) é movido no driver ao reaparecer: um `SetWindowPos` com a janela escondida não chegava ao Wayland e o menu abria na posição antiga.
- Perder a conexão Wayland encerra o processo (`_exit(1)`) em vez de deixá-lo girando.
- Injeção para testes sem display, em `WB_SHOT_DIR`: arquivo `click` (`hwnd x y`, coordenadas da superfície), `type` (`hwnd texto`, com `{enter}`, `{ctrl+enter}`…) e `<pid>-windows.txt` com as janelas, e `drop` (`hwnd x y` e depois um caminho Unix por linha: arrasta e solta esses arquivos ali). Na barra de comando do Studio, `{ctrl+enter}` executa.
- O File > Exit termina o Studio em ~5 s (a causa estava no áudio e na saída do processo, [audio.md](audio.md) e [processes.md](processes.md)).
- Menus sem dono (Qt: `WS_POPUP` sem owner) só viram popup `xdg` pendurado na janela ativa. No weston headless ninguém recebe foco, então o menu File saía como top-level e o compositor o punha em qualquer lugar. O clique de depuração (`WB_SHOT_DIR`/`click`) agora ativa o top-level antes, como faz um clique real, e o menu abre sob o botão.

## DirectWrite (fase 10)

O `dlls/dwrite/dwrite.c` implementa o que Skia e Chromium usam: `IDWriteFactory`, `1` e `2`, coleção do sistema, coleções e loaders próprios do programa, `IDWriteFontFace`, parâmetros de renderização, `IDWriteGlyphRunAnalysis`, fallback do sistema (`IDWriteFontFallback`) e interop GDI (`LOGFONT` <-> fonte). Text layout, text format e o analisador de texto não existem (o Chromium molda com HarfBuzz e desenha com Skia): devolvem `E_NOTIMPL`.

- **Coleção do sistema.** Vem do fontconfig pelo host (`NtWbUnixCall`, lib `WB_UNIX_DWRITE`, `include/wb/dwriteinfo.h`, `src/gui/dwrite.c`): família, estilo, peso, largura e o caminho unix, que a DLL abre como `Z:minho`. Só fontes escaláveis TrueType/CFF.
- **Faces.** A DLL tem os bytes do arquivo (mapeado pelo loader local, ou um fragmento único do stream de um loader do programa) e passa o ponteiro para o host, que abre uma face FreeType sobre essa memória. Índices de glifo, métricas em unidades de design, contornos (quadráticas viram cúbicas para o `ID2D1SimplifiedGeometrySink`) e bitmaps de cobertura vêm do host; `TryGetFontTable` lê o diretório sfnt na própria DLL.
- **Glyph run analysis.** Cada glifo é renderizado no host (FreeType, tamanho em pixels e matriz 2x2) e composto num buffer 8 bits. A textura `CLEARTYPE_3x1` repete o cinza nos três canais; com `DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE` ou modo aliased a textura é a `ALIASED_1x1`. Os parâmetros padrão têm nível ClearType 0.
- **Correspondência e simulações.** Estilo, depois largura, depois peso; negrito pedido sem face negrita vira simulação bold (`FT_GlyphSlot_Embolden`), itálico sem face itálica vira oblíquo.
- **Fallback.** O fontconfig escolhe a fonte que tem o caractere (`FcFontSort` com charset); o trecho mapeado cresce enquanto a mesma fonte cobre o texto.
- **Interop GDI.** `CreateFontFromLOGFONT` procura a família; se não existe (Arial, Segoe UI…) pede ao fontconfig a mais próxima.
- **Teste.** `dwrite_basic` (38 checks, sem nomes de fonte na saída porque dependem do host).

## Janelas de outro processo (fase 10)

O Chromium desenha os quadros no processo de GPU: recebe o HWND do browser por IPC e pinta com `GetDC`/`BitBlt`/`ReleaseDC` (`SoftwareOutputDeviceWinDirect`, com `--disable-gpu`). No Windows funciona porque o win32k é um só para a sessão. Aqui cada processo tem as suas janelas, então o dono publica os top-levels no wbserver (`src/wbcore/win_remote.c`):

- **Slot de HWND.** Todo processo com display pede um slot ao wbserver (`WBS_WIN_SLOT`) na primeira `CreateWindowEx`. O HWND carrega o slot: `WB_HWND_DESKTOP + 4 * (slot * MAX_WINDOWS + índice)`. Um HWND com slot que não é o nosso é de outro processo. Sem display (`WB_NO_DISPLAY`, testes) ou com `WB_NO_WIN_SHARE=1` o slot é 0 e os HWNDs ficam como antes.
- **Pixels.** Os bits de um top-level ficam num memfd: uma página de cabeçalho (`struct wb_shared_hdr`: tamanho, estilo, retângulo sujo, `stale`) e depois os pixels. O memfd é publicado sob o HWND (`WBS_WIN_PUBLISH`). Um resize publica outro e marca o cabeçalho antigo como `stale`; o `DestroyWindow` retira (`WBS_WIN_REMOVE`).
- **Desenho.** O outro processo mapeia o memfd (`WBS_WIN_QUERY`) e ganha um `wb_surface` próprio sobre ele, então o gdi32 desenha como numa janela sua. O `ReleaseDC` (`NtUserFlushSurface`) junta o retângulo sujo ao cabeçalho e escreve no eventfd do dono (`WBS_WIN_NOTIFY`); uma thread do dono apresenta.
- **`GetWindowLong`** de um HWND alheio responde estilo e estilo estendido (o Chromium testa `WS_EX_LAYERED`); o resto dá 0.
- **`CreateDIBSection` com seção.** Os bits são uma view da seção do chamador (offset alinhado a 64K), como no Windows. O Chromium desenha pela sua própria view do mesmo shared memory.
- **Limites.** Só o caminho de software. Mensagens, retângulos, `SetParent` e swap chains (DXGI, Vulkan, EGL) numa janela de outro processo não existem: o VS Code roda com `--disable-gpu` (ou `"disable-hardware-acceleration": true` no `argv.json`).

## Testes

- **Captura das janelas de um processo.** Com `WB_SHOT_DIR=<pasta>`, cada `touch <pasta>/shot` faz todo processo WinBridge gravar os pixels das suas janelas top-level visíveis em `<pasta>/<pid>-win-<hwnd>-<w>x<h>.ppm`. Só o conteúdo GDI da janela entra (subsurfaces GL/Vulkan não), e nada da tela do usuário.
- **Suíte automática.** `tests/gui_basic.c` tem 86 checks e roda dentro do `make test` com `WB_NO_DISPLAY=1`: sem display, mas com FreeType. Cobre:
  - classes e ordem das mensagens de criação
  - texto e longs da janela, filhos
  - post/peek com filtro, `SendMessage` entre threads, ordem do `WM_QUIT`
  - `MsgWait`, timers e `TIMERPROC`
  - pintura com conferência de pixels, DC de memória, ROPs
  - texto (extent, métricas, `DrawText`)
  - janelas ANSI, `wsprintf`, `RegisterWindowMessage`
  - ordem da destruição
- **Suíte da 7b.** `tests/gui_qtlike.c` tem 70 checks, também no `make test`. Cobre regiões, clip em lista (com conferência de pixels), `ALTERNATE`/`WINDING`, paths, `RoundRect`, world transform, hit-test não-cliente (`HTCLOSE` vira `WM_CLOSE`), cursores e ícones, z-order, props, hooks, monitores, `dwmapi`/`uxtheme`, clipboard, clip com mais de 64 bandas e DIB section bottom-up.
- **DPI (7c-4).** `tests/dpi_basic.c` tem 38 checks e roda no `make test`. O gancho de teste `WB_DPI_TEST_SCALE` (só sem display) muda a escala da saída virtual. Cobre unaware a 150 %, troca para `PerMonitorV2`, segunda chamada negada, métricas e fontes escaladas, `WM_GETDPISCALEDSIZE`/`WM_DPICHANGED` a 200 % e `FindResource` no manifesto do próprio exe. Como o gancho não existe no Windows, a saída esperada foi escrita a partir do comportamento documentado.
- **OpenGL (7c-5).** `tests/gl_basic.c` tem 39 checks e roda no `make test`, em EGL surfaceless. Cobre:
  - pixel formats (`Choose`/`Describe`/`Set`/`Get`; o segundo `SetPixelFormat` com outro formato falha);
  - contextos e corrente por thread;
  - argumentos `float`/`double`/ponteiro/`GLboolean`;
  - `glGetError`, `wglGetProcAddress` com e sem contexto;
  - `wglChoosePixelFormatARB`, contexto 3.3 core;
  - `SwapBuffers` conferido com `GetPixel`.
  A saída esperada foi gravada rodando o mesmo `.exe` no Windows 11 nativo.
- **Resize GL (7c-6).** `tests/gl_resize.c` tem 10 checks e roda no `make test`. Um top-level com um filho GL muda de tamanho 20 vezes. O `WM_SIZE` move o filho e desenha um quadro na hora (azul com borda verde de 1 px pelo scissor). Cada quadro confere os cantos e o centro no back buffer e na janela (`GetPixel` depois do `SwapBuffers`). Também cobre o filho redimensionado sozinho e o `wglMakeCurrent` depois de um resize. Resultado: zero quadros ruins, com saída igual à do Windows 11 nativo (lá, `GetPixel` espera até 100 ms pelo present assíncrono).
- **Qt do Studio (7c).** `tests/qt_core.c` e `tests/qt_hello.c` rodam no `make test` quando há um Studio instalado (`STUDIO_DIR`, detectado em `/mnt/c/Users/*/AppData/Local/Roblox/Versions`); sem ele imprimem `SKIP`.
- **Demo manual da 7b.** `tests/gui_demo7b.c`: moldura própria (arrastar a barra, duplo clique, bordas, botões), dois filhos sobrepostos com cursores próprios (mão, texto), popup no botão direito, Ctrl+C/Ctrl+V pelo clipboard e as formas do gdi32:
  ```sh
  ./build/winbridge build/tests/gui_demo7b.exe          # --auto: abre o popup, salva build/demo7b_*.bmp e sai
  ```
- **Demo manual.** `tests/gui_demo.c` abre uma janela real:
  ```sh
  ./build/winbridge build/tests/gui_demo.exe
  ```
  Digitar edita o texto, clicar desenha quadrados, Esc ou fechar sai, e um timer anima uma barra. No WSLg, `WAYLAND_DEBUG=1` mostra o `set_title`, o buffer 640x400 e cerca de 30 commits com damage por segundo.

## Arrastar e soltar arquivos (de outros programas)

- **Wayland:** uma oferta de `wl_data_device` com `text/uri-list` é aceita como cópia. A lista é lida no `enter`, porque os programas olham os dados já no `DragEnter` para decidir se aceitam. `motion`, `leave` e `drop` seguem para o host (`wb_gui_host.dnd`, interface v10), e o `drop` termina com `wl_data_offer_finish`.
- **Host:** os `file://` viram caminhos do Windows (`C:` dentro do prefix, `Z:` fora, com `%XX` decodificado) num bloco `CF_HDROP` (`DROPFILES` + caminhos UTF-16), e `WB_WM_DND` vai para a thread do top-level sob o cursor, com a posição em pixels de tela.
- **user32/ole32:** o `DispatchMessage` entrega `WB_WM_DND` ao `WbDndMessage` do ole32. O `RegisterDragDrop` guarda o alvo na propriedade `OleDropTargetInterface` da janela, como o Windows. O alvo da janela sob o cursor (subindo pelos pais) recebe `DragEnter`, `DragOver`, `DragLeave` e `Drop`, com um `IDataObject` que oferece `CF_HDROP`. Trocar de janela no meio do arrasto dá `DragLeave` numa e `DragEnter` na outra, e um alvo que respondeu `DROPEFFECT_NONE` recebe `DragLeave` em vez de `Drop`.
- É o caminho do Qt (`QWindowsOleDropTarget`): no Studio, soltar um `.rbxm` no viewport insere o modelo, e um `.rbxl` abre o place.
- **Não implementado:** arrastar de dentro do programa para fora (`DoDragDrop` cancela na hora).
- **Teste:** `tests/dnd_basic.c` precisa de `WB_SHOT_DIR` e das variáveis `WBTEST_DROP_*` (ver o cabeçalho), por isso fica fora do `make test`.
