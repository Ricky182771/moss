# Guía: 5. Estructura de directorios
> Las reglas resumidas están en [AGENTS.md](../AGENTS.md).

Qué va en cada lado y por qué. Qué hace cada archivo lo dice su encabezado.

## 5. Estructura de directorios

```text
moss/
├── core/        chatbot_core: HTTP, historial, configuración, errores. Headers públicos en include/chatbot/
├── markdown/    chatbot_markdown: parseo con md4c, sanitize, bloques con su rango en bytes
├── process/     chatbot_process: programas externos sin shell y, en Linux, los comandos de Moss Code
├── code/        chatbot_code: el motor de Moss Code (18-moss-code.md)
├── cli/         chatbot_cli_lib (sin FTXUI), chatbot_cli_ui (dibujo) y el ejecutable moss
├── rpc/         chatbot_rpc_lib y el ejecutable moss-rpc; PROTOCOL.md
├── gui/         la app de Flutter (16-gui.md)
├── tests/       pruebas de core, markdown y cli; data/ trae las muestras
├── tools/       paquetes, sonda, servidor falso, vista previa de markdown y pruebas a mano
├── packaging/   nfpm, .desktop, ícono, metainfo y avisos de terceros
└── cmake/       reglas de dependencias, parche de FTXUI y manifiesto de Windows
```

### Dependencias

Las revisan `chatbot_forbid_ui_dependencies` (`cmake/dependency_rules.cmake`, al configurar) y `chatbot_include_rules` (`tests/include_rules.cmake`, en `ctest`).

| Biblioteca | Namespace | Puede usar |
|---|---|---|
| `chatbot_core` | `chatbot` | libcurl y nlohmann/json. Ni FTXUI ni la terminal |
| `chatbot_markdown` | `chatbot::md` | md4c, en privado. Ni core ni FTXUI |
| `chatbot_process` | `chatbot::process` | core |
| `chatbot_code` | `chatbot::code` | core, process y nlohmann/json (privado). No calcula las carpetas de Moss: `cli/` se las pasa |
| `chatbot_cli_lib` | `chatbot::cli` | core, markdown, process, code (con `CHATBOT_BUILD_CODE`) y nlohmann/json (privado). Nunca FTXUI ni `core/src` |
| `chatbot_cli_ui` | `chatbot::cli`, `chatbot::md` | `chatbot_cli_lib`, `ftxui::dom` y `ftxui::screen`: dibuja sin terminal |
| `chatbot_rpc_lib`, `moss-rpc` | `chatbot::rpc` | `chatbot_cli_lib` y nlohmann/json. Nunca FTXUI ni `chatbot_cli_ui` |

- Solo `moss` y `chatbot_ui_tests` enlazan `ftxui::component`. Las pruebas lo necesitan para mandarle eventos reales a `SettingsScreen`, `TextArea` y `CodeScreen`, y dibujar sin abrir una terminal.
- `text_edit` está en `chatbot_cli_ui` aunque no dibuja: mide con `ftxui::string_width`, para coincidir siempre con el dibujo.
- CMake elige el `.cpp` de `moss code`: con `CHATBOT_BUILD_CODE=OFF`, uno que sale con 69.
- `moss-rpc` se compila siempre, también en Windows. **Lo que cambie el protocolo se documenta en `rpc/PROTOCOL.md` en el mismo PR**, con su tabla de estado.

### `Session`

`Session` (`cli/src/session.h`) es la lógica de la app que no depende de FTXUI, y la comparten la TUI y `moss-rpc`. **Lo nuevo que no dependa de FTXUI va ahí, no en `main.cpp`.** `CodeMode` (`code_mode.h`) es lo mismo para la pantalla de Moss Code.

- Solo se usa desde el hilo de la interfaz. Todo lo del mundo (rutas, entorno, fábricas, reloj) llega en `SessionEnvironment`; el real lo arma `app_session_environment()`. Con `load_startup_config()`, las dos interfaces arrancan igual.
- En `main.cpp` se declara después de `screen` y se destruye antes: el runner cancela y hace join, y lo que encole durante ese join nunca corre, porque después de `Loop()` FTXUI ya no ejecuta tareas.
- Con una respuesta en curso, los guardados de F2 devuelven `kWaitOrCancel` sin escribir nada.
- `/model` y `settings.provider.switch` pasan por `switch_model`, que usa la misma validación y escritura que F2. Nunca toca `credentials.json`.
- Orden al guardar en F2: los ajustes del modelo antes que el proveedor, porque guardar el proveedor puede cambiar de modelo.
- Al guardar un proveedor, primero la key (`KeyStore`, guía 7): si falla, `config.json` no queda apuntando a un proveedor sin key. Al borrar un endpoint, al revés: a lo más queda una key sin uso.
- `OnFinished` llega con el par ya guardado. Trae el texto que regresa a la caja, solo si la caja está vacía.

Las dos pantallas, `main.cpp` y `code_screen.cpp`, comparten `scroll.h`, `key_events.h`, `appearance_startup.h`, `screen_input.h`, `prompt_menus.h` y `settings_binding.h`. Una entrada de herramienta (`EntryKind::Tool`) solo la crea el modo código: no se guarda con los chats y el RPC la manda como aviso vacío.

### Plataforma

Lo que cambia entre POSIX y Windows está en `chatbot/platform.h`, `clipboard_*`, `interrupt_*`, `child_process_*`, `project_root_*` y `protocol_stdio`. CMake elige el `.cpp`.

- Nada de `#ifdef` en la lógica (en las pruebas sí, para lo que solo existe en un sistema). Las funciones puras que cambian reciben un `Os`: así las reglas de Windows también se prueban en Linux.
- `std::string` es UTF-8 en todas partes. En Windows lo garantiza el manifiesto (`activeCodePage`) y las llamadas a Win32 usan la versión W. `<windows.h>`, solo en los `.cpp` de Windows.
- `write_file_atomic` es la única escritura atómica. En Windows reintenta hasta 5 veces si el archivo está en uso.
- `stdin_is_terminal` usa `GetConsoleMode` y no `_isatty`, que da verdadero con `NUL`.
- `windows_build` pregunta a `RtlGetVersion`: `GetVersionExW` depende del manifiesto.
- **Ctrl+C en Windows:** FTXUI deja puesto `ENABLE_PROCESSED_INPUT` y la consola convierte Ctrl+C en una señal que mata el proceso dentro de `Loop()`, sin cerrar nada. `ConsoleInputScope` quita ese bit y Ctrl+C llega como tecla. Ctrl+Break y cerrar la ventana siguen terminando de golpe.

### Dibujo

- **Colores:** solo en `Theme` (`theme.cpp`; agregar un tema es agregar una entrada, y las pruebas revisan su contraste). Las vistas reciben una `Palette`. Ningún `Color::`, `dim`, `inverted` ni `bgcolor` fuera de `theme.cpp`.
- **Símbolos:** la tabla de `glyphs.cpp`, con `Palette::glyph`. `test_glyphs.cpp` revisa que en `cli/src` no haya otro carácter fuera de ASCII. Algunos respaldos miden más que su símbolo (`☑` → `[x]`): el layout tiene que medir el texto. El texto del modelo, del usuario o de un archivo nunca se cambia.
- **Símbolos automáticos:** Sencillos solo en Windows con build menor a 22000 (o desconocido), sin `WT_SESSION` ni `TERM_PROGRAM`.
- La caché de `HistoryView` incluye `Palette::key()`, el pensamiento y su estado, y el número del primer bloque de código. Si algo nuevo cambia el dibujo, tiene que entrar en su llave.
- **Todo texto externo pasa por `md::sanitize`** antes de dibujarse (controles → U+FFFD, tab → 4 espacios). FTXUI descarta esos caracteres en `text()` sin dejar rastro, y escribe sin filtrar la URL de `hyperlink`: por eso las URL además pasan por `hyperlink_target`.
- **Cursor y elegido** (`list_style`): el cursor es la fila completa con `selection()`, solo con el foco; lo elegido lleva `●`.
- `hit_test` y los botones usan las cajas del cuadro anterior: no metas un `render` en medio.

### Preguntas (s/n)

`yes_no_answer` (`yes_no.h`): `s`/`S` sí, `n`/`N` no, Esc cancela y lo dice, y lo demás se ignora. Con una pregunta abierta, `main.cpp` le da todo evento: ni F2 ni Ctrl+B/O/N la saltan. Ignorar lo demás importa: los `Event::Custom` de cada `post` llegan solos y no deben contestar nada.

### Conversación

- **Pensamiento:** va en `Entry::reasoning`, aparte del texto. El chat nunca lo reenvía, y queda fuera de exportar, de `/copiar`, del título y de los números de los bloques. Mientras llega solo se dibuja el final del texto, para que el costo no crezca con él. Plegado o abierto es solo de la sesión.
- **Búsqueda:** `RequestRunner::start_with_search` busca y llama al modelo en el mismo hilo y con el mismo `CancelToken`. El bloque de resultados reemplaza el contenido del último `User` (`attach_search`). Las "Fuentes" se arman a mano, sin parsear markdown.
- **Bloques de código:** se numeran desde 1 en toda la conversación, en el orden en que se dibujan (`collect_code_blocks`; `CodeBlockIndex` es lo mismo con caché).
- **Barra lateral:** renombrar no cambia `updated_at`, así que la conversación no sube. No hay `⋯` al pasar el puntero: en 28 columnas le quitaría espacio al título.
- **Lista de modelos** (`ModelsLoader`): un hilo y un `CancelToken` por petición. Pedir otra lista o cerrar cancela la anterior sin esperarla; el destructor une los hilos.

### Comandos

`kCommands` (`commands.h`) es la única lista. `command_name(ParsedCommand::Type)` liga cada tipo con su entrada: un tipo nuevo sin caso no compila. Un comando no disponible se ve con su motivo, pero se puede elegir igual. La nota da primero lo que no se arregla esperando (proveedor, key).

### Copiar, guardar y exportar

- Las acciones (`block_actions.h`) devuelven un `ActionResult` sin tocar la conversación, el scroll ni la caja. Los comandos lo ponen en el historial; los botones, en la línea de estado, y funcionan también con una respuesta en curso.
- **Portapapeles:** `clipboard_methods` (pura) da el orden; por SSH, OSC 52 primero, para que llegue a tu máquina. Los programas corren con `posix_spawnp`, sin shell, con el texto por stdin y tope de 2 s. En Windows se usa Win32 y no `clip.exe`, que revuelve el UTF-8 según la página de códigos. OSC 52 se escribe desde el hilo de la interfaz, el mismo con el que dibuja FTXUI.
- **Descargas:** `create_new_file` nunca sobrescribe, no sigue enlaces (`O_EXCL | O_NOFOLLOW`) ni crea ejecutables. Las reglas de nombres de Windows valen en todos los sistemas, para poder copiar los archivos de uno a otro.
- **Exportar** usa solo los pares guardados. Las URL de "Fuentes" pasan otra vez por `is_web_url`.

### Pegado

- Moss activa el pegado entre corchetes (`?2004`) antes de `Loop()`, y lo apaga al salir y al suspender con Ctrl+Z. `BracketedPaste` junta lo que llega entre las marcas, también un Ctrl+C. Todo acaba en `deliver_paste`, como un solo `Event::Character`.
- **Salida de emergencia** si nunca llega `201~`: se mide en cuadros dibujados, no entre eventos. Antes del primer evento de un lote, FTXUI parsea el lote entero sin dibujar (hasta casi 1 s en `tsan`); medido entre eventos, un pegado grande se partía y sus `\r` enviaban el mensaje. Por eso, con un pegado abierto, se pide cada cuadro con `RequestAnimationFrame`.
- Un `"\n"` solo se inserta a mano en la caja: `Event` compara el texto y sería Enter.
- Los avisos nunca llevan el texto pegado: por ahí pasa la API key.
- En Windows, Ctrl+V y Shift+Insert leen el portapapeles; en POSIX pega la terminal. Sin pegado entre corchetes, cada salto llega como Enter: es una limitación, sin adivinar por tiempos.

### Ajuste de línea

`TextEdit` (el modelo) y `TextArea` (el componente) son solo para los campos de varias líneas; los de una siguen con `ftxui::Input`.

- La última columna se reserva para el cursor. Se corta después del último espacio que cabe; si ese espacio ya no cabe, cuelga en la columna reservada, para que ninguna fila empiece con él. Nunca se tira ni se junta un espacio: lo que se envía es lo que se escribió.
- Lo que se dibuja sale de `glyph_cell`, y una prueba lo compara con `ftxui::text`. Única diferencia, a propósito: los combinantes de un glifo ancho van en su primera celda, porque `Screen::ToString` se salta la segunda y se perderían.
- `relayout` redistribuye solo desde donde pudo cambiar; una prueba lo compara con `layout` completo tras ediciones al azar. Peor caso: una línea larga sin espacios, unos 4 ms con 256 KiB en release.
- El cursor lleva `Affinity` porque en un corte suave la misma posición puede estar al final de una fila o al principio de la siguiente.
- `TextArea` pide otra pasada de layout (`Node::Check`, como `flexbox`) si el ancho no es el que supuso. La barra sale solo si el texto no cabe a todo el ancho: así no oscila.
- En solo lectura, la rueda lleva el cursor a la primera fila visible; si no, otra pasada con distinto alto regresaría la vista al cursor.
