# Cambios

Cada versión, con lo que trae para quien la instala. De aquí salen las notas
del GitHub Release (`tools/release-notes.sh`, `guias/17-empaquetado.md`). El
orden en que se hizo todo está en `guias/HISTORIAL.md`.

## Sin publicar

- **Tus API keys ya no quedan en claro en el disco:** en Linux van al llavero
  del sistema y en Windows se cifran con tu cuenta. Las que tenías se pasan
  solas la primera vez que abres Moss. Sin llavero todo sigue como antes, y
  Moss te lo dice al guardar una key. `CHAT_KEY_STORE=file` lo desactiva.
- **Si llevas Moss en una memoria USB**, la key ya no viaja con ella: queda
  cifrada en la primera computadora donde abras esta versión, y las demás te la
  piden otra vez. Tenla a la mano antes de actualizar.
- Si regresas a una versión anterior de Moss, dirá que `credentials.json` "no
  es un archivo de credenciales de la versión 1" y no lo tocará. Abre antes
  esta versión con `CHAT_KEY_STORE=file` para regresarlas al archivo.
- **Se quitaron el bot de Telegram y los addons**, de la terminal, la ventana y
  los paquetes. Tu configuración sigue abriendo igual. Si tenías el bot como
  servicio, apágalo antes de actualizar:
  `systemctl --user disable --now moss-telegram`.
- **Moss Code edita archivos** (`moss code`): crea y cambia archivos del
  proyecto y te enseña cada cambio antes de aplicarlo. Modos Preguntar,
  Aceptar ediciones y Plan (Shift+Tab), reglas por proyecto en `.moss/` y
  `/deshacer`. Nunca escribe fuera del proyecto, en `.git` ni en `.moss`.
- **Moss Code corre comandos** (solo en Linux): el modelo compila y prueba lo
  que cambia. Cada comando se pregunta, completo, y puedes permitirlo para
  siempre en ese proyecto. Borrar, publicar o usar `sudo` siempre pregunta. Lo
  que corre sin preguntar va aislado si tienes `bubblewrap`. `!comando` corre
  uno tuyo.
- **Moss Code guarda cada sesión** después de cada mensaje. Si se va la luz,
  `moss code --continuar` sigue donde ibas; `/reanudar` lista, abre y borra las
  de la carpeta. Lo que quedó a medias no se vuelve a correr solo.
- **Los turnos largos ya no truenan:** la pantalla dice cuánto contexto va, y al
  llenarse Moss quita resultados viejos y resume lo anterior, sin tocar tu
  historial. También `/contexto`, `/compact` y la ventana de cada modelo en F2.
- **`/init`** explora el proyecto y escribe su `AGENTS.md`.

## 1.0.0
Primera versión estable de Moss

## 0.1.0

Primera versión de Moss: un asistente con el que platicas por escrito, con
interfaz gráfica y de terminal, para Linux y Windows. Usa el proveedor de
inteligencia artificial que tú elijas (por ejemplo, NVIDIA NIM, con su plan
gratuito) con tu propia API key.

- **Chat:** la respuesta aparece mientras llega, se puede detener, y en los
  modelos que razonan se ve lo que van pensando. Markdown y bloques de
  código con Copiar y Guardar.
- **Tus chats**, guardados en tu computadora: buscar, renombrar, exportar y
  borrar.
- **Búsqueda web** con Tavily (con tu key): responde con las fuentes.
- **Configuración:** proveedor y modelo (cualquiera compatible con la API de
  OpenAI), ajustes del modelo, instrucciones del sistema, y colores y
  accesibilidad (tema, tamaño del texto, más contraste y menos animaciones).
- **Interfaz de terminal** (`moss`): lo mismo, en la terminal.
- **Modo portable** en Windows: todo en la carpeta `datos`, para llevarlo en
  una memoria USB.
- **Bot de Telegram** (solo Linux): Moss en Telegram, como servicio, con
  acceso por invitación y límites diarios, configurado desde la app.

Descargas: `.rpm` (Fedora), `.deb` (Debian 12, Ubuntu 22.04 o más nuevos) y
`.tar.gz` para Linux x86_64; ZIP para Windows 10 y 11 de 64 bits. Con
`SHA256SUMS`.

Lo que todavía falta:

- **Windows sin firma digital:** al abrir Moss, SmartScreen avisa ("Windows
  protegió su PC"), y en Windows 11, con el Control Inteligente de
  Aplicaciones encendido, Moss no abre. El `LEEME.txt` del ZIP explica qué
  hacer con SmartScreen.
- En modo portable, la key queda sin cifrar en la carpeta `datos`.
- Sin versiones para ARM ni macOS.
