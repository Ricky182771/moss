# Usar Moss en la terminal

Cómo se usa `moss`, la interfaz de terminal. Para configurarlo: [configurar.md](configurar.md). La ventana (`moss-gui`): [gui/README.md](../gui/README.md).

## Ejecutar

Instalado, es `moss`; con el ZIP de Windows, `moss.exe` ([En Windows](#en-windows)); compilado, `./build/release/cli/moss`.

| Tecla | Acción |
|---|---|
| Enter | Envía el mensaje o ejecuta el comando |
| `\` + Enter, o Alt+Enter | Nueva línea (Alt+Enter, no en Windows: es pantalla completa) |
| `/` | Al principio de la caja, abre el [menú de comandos](#comandos) |
| Esc | Cierra el menú; si no hay, cancela la respuesta y el texto regresa a la caja |
| ↑ / ↓, ← / → | Mueven el cursor en la caja; con Ctrl, ← y → van por palabra |
| Insert | Cambia entre insertar y sobrescribir |
| PgUp / PgDn, rueda | Recorren el historial |
| Home / End | Inicio o final de la fila; con la caja vacía, del historial |
| F2 | Abre o cierra la configuración |
| Ctrl+N | Conversación nueva |
| Ctrl+B | Muestra u oculta la barra de conversaciones |
| Ctrl+O | Pasa a la barra de conversaciones (en [Moss Code](19-moss-code-uso.md) es otra cosa) |
| Ctrl+T | Abre o cierra el [pensamiento](#pensamiento-del-modelo) de todas las respuestas |
| Ctrl+C | Sale |

## Barra de conversaciones

A la izquierda, tus chats por fecha. `●` marca el abierto; `⌕`, los que usaron `/buscar`; los que no se pueden leer salen al final, como `(ilegible)`.

- Se ve sola con 100 columnas o más. Arrastra su borde derecho para cambiar el ancho; no se guarda al salir.
- Con Ctrl+O toma el foco: ↑/↓ se mueven, Enter abre, **r** renombra, **e** exporta, Supr borra (pregunta antes) y Esc regresa a la caja.
- Con el ratón: clic abre; clic derecho, un menú con Renombrar, Exportar y Borrar.
- Un título mide hasta 60 caracteres. Renombrar no cuenta como actividad: el chat no sube en la lista.
- Con una respuesta en curso puedes renombrar y exportar, pero no abrir, borrar ni crear.

## Caja de entrada y pegar

La caja crece hasta 8 filas (o un tercio de la terminal) y después se desplaza. El ajuste de línea es solo de pantalla: se envía exactamente lo que escribiste. Shift+Enter y Ctrl+Enter no se distinguen de Enter en la terminal.

Pega con el atajo de tu terminal (en Linux, casi siempre Ctrl+Shift+V). Un texto de varias líneas queda completo en la caja, sin enviarse, y los tabuladores pasan a 4 espacios. Un pegado de más de 256 KiB se recorta y avisa. Si tu terminal no soporta el *pegado entre corchetes*, cada salto de línea llega como Enter y envía el mensaje a la mitad: pega una sola línea o usa otra terminal.

Si subes en el historial, la vista se queda donde está aunque llegue texto, y la línea de estado dice `↓ Hay más abajo`.

Moss captura el ratón. Para seleccionar texto, mantén Shift mientras arrastras; para abrir un enlace, Shift+clic.

## Comandos

Con `/` al principio de la caja aparece el menú, que se filtra mientras escribes.

| Comando | Qué hace |
|---|---|
| `/buscar <consulta>` | Busca en la web y responde con fuentes ([Búsqueda web](configurar.md#búsqueda-web)) |
| `/copiar [número]` | Copia un bloque de código; sin número, el último |
| `/guardar [número [nombre]]` | Guarda un bloque en un archivo |
| `/exportar` | Exporta la conversación a Markdown |
| `/model [proveedor] [modelo]` | Cambia de modelo o de proveedor ([abajo](#cambiar-de-modelo-con-model)) |

- ↑/↓ mueven el cursor y Tab completa. Enter completa y ejecuta, salvo `/buscar`, que espera tu consulta.
- Un comando que ahora no sirve se ve atenuado, con el motivo.
- Los comandos van en minúsculas. Cualquier otro texto que empiece con `/` se envía como mensaje.

## Cambiar de modelo con /model

Cambia de modelo o de proveedor sin salir de la conversación, y se guarda igual que en F2. Solo deja elegir proveedores con key guardada, o locales.

| Escribes | Hace |
|---|---|
| `/model` | Abre el selector de proveedores |
| `/model <proveedor>` | Abre la lista de modelos de ese proveedor |
| `/model <modelo>` | Cambia el modelo en el proveedor actual |
| `/model <proveedor> <modelo>` | Cambia los dos |

- `<proveedor>` es su [id](configurar.md#proveedor-y-modelo) o el de uno de tus [endpoints](configurar.md#endpoints-personalizados): `/model omniroute qwen3`. Una sola palabra que no es un id se toma como modelo.
- En la lista, si no aparece el que buscas, la última fila usa lo que escribiste.
- El modelo no se comprueba: si no existe, lo dice el siguiente mensaje.
- No funciona con una respuesta en curso ni con `CHAT_MODEL` definida; con `CHAT_BASE_URL`, solo cambia el modelo.

## Markdown en las respuestas

Las respuestas se muestran con formato mientras llegan; tus mensajes, como texto plano. Además de lo común (encabezados, listas, citas, tablas, código, enlaces), se ven tareas, alertas de GitHub, notas al pie y `==resaltado==`.

- Una tabla que no cabe se muestra como tarjetas `Encabezado: valor`.
- Las imágenes salen como `[imagen: descripción]` con su dirección; las fórmulas de LaTeX y el HTML, como texto.
- Los caracteres que podrían alterar la terminal se cambian por `�`.

Para ver un archivo markdown sin usar la API: `./build/release/tools/md_preview --width 60 archivo.md` (también `--theme`, `--background` y `--symbols`).

## Pensamiento del modelo

Algunos modelos mandan su "pensamiento" aparte de la respuesta. Moss lo muestra arriba, en una línea que se abre con un clic:

```text
▸ Pensamiento · 1 240 palabras
```

- Mientras llega se ven sus últimas 6 líneas; con el primer texto de la respuesta se pliega solo.
- Se guarda con el chat (hasta 256 KiB por respuesta), pero **nunca se le vuelve a mandar al modelo**, ni cuenta para copiar o exportar.
- Si el modelo se queda sin tokens pensando, el error lo dice: sube el máximo de salida en Configuración del modelo.
- OpenAI y Gemini no lo devuelven.

## Copiar, guardar y exportar

Los bloques de código se numeran en toda la conversación (`#3 · cpp`).

**Con el ratón:** cada bloque lleva `[Copiar]` y `[Guardar]`, y la barra de título, `[Exportar]`. Funcionan también mientras llega la respuesta; si el bloque está incompleto, el aviso lo dice. En una terminal angosta se acortan a `[C]` y `[G]`, o no salen.

**Con comandos:** `/copiar 3`, `/guardar 3 suma.cpp`, `/exportar`. Esperan a que termine la respuesta.

- Nunca se sobrescribe un archivo (se usa `suma-2.cpp`…) ni se crea como ejecutable.
- El nombre no puede llevar `/`, `\`, `..` ni `< > : " | ? *`, empezar con `.`, terminar en punto o espacio, ni ser un nombre reservado de Windows (`con.cpp`): así el archivo se puede copiar a cualquier sistema.
- Lo exportado lleva el título, la fecha, el modelo, tus preguntas, las respuestas y las fuentes. Nunca las instrucciones del sistema, keys, avisos ni errores.

**Cómo se copia:** con `wl-copy` (paquete `wl-clipboard`), `xclip` o `xsel`; con `termux-clipboard-set` en Termux, o con el portapapeles de Windows. Por SSH, o si no hay ninguno, con la secuencia OSC 52 de la terminal (hasta 100 000 bytes), que soportan Kitty, WezTerm, foot, Alacritty y Ghostty. Dentro de tmux puede hacer falta `set -g allow-passthrough on` o `set -g set-clipboard on`.

**Dónde se guarda:** en una carpeta `moss/` dentro de la primera que aplique:

1. `CHAT_DOWNLOAD_DIR`;
2. la carpeta de descargas de tu escritorio (`XDG_DOWNLOAD_DIR` en `~/.config/user-dirs.dirs`);
3. en Termux, `~/storage/downloads` (después de correr `termux-setup-storage`);
4. `~/Descargas` o `~/Downloads`;
5. tu carpeta personal.

En Windows: `CHAT_DOWNLOAD_DIR`, tu carpeta Descargas o `%USERPROFILE%`.

## En Windows

Corre `moss.exe` desde **Windows Terminal** (recomendado), CMD o PowerShell, o con doble clic. En la terminal de MSYS2 (mintty) no funciona: no es una consola de Windows. Dónde se guarda todo: [configurar.md](configurar.md#archivos-y-variables).

- **Pegar:** Ctrl+V, Ctrl+Shift+V o Shift+Insert, en la caja o en el campo de la configuración que tenga el foco.
- **Doble clic:** si Moss no puede arrancar, enseña el error y espera a que presiones Enter.
- **La key** no va cifrada: la protege la carpeta de tu perfil, que solo tu usuario puede leer.
- **HTTPS** usa Schannel y los certificados de Windows; en Windows 10, hasta TLS 1.2. En redes que bloquean CRL/OCSP la conexión sigue: la revocación se revisa cuando se puede, y la cadena del certificado, siempre.
- **Ctrl+C** sale limpio. Ctrl+Break y cerrar la ventana terminan de golpe: la respuesta en curso se pierde y `chcp` puede quedar en 65001.

En la consola de Windows 10 (conhost, sin Windows Terminal):

- Moss usa símbolos sencillos, porque la fuente no tiene los demás.
- **Shift + arrastrar** selecciona texto y **Enter** lo copia; Shift + clic derecho pega. La selección toma líneas completas: cierra la barra con Ctrl+B antes, o usa `[Copiar]`.
- Mientras hay una selección, la consola detiene la pantalla. No es una falla: lo que llegó aparece al terminar.
