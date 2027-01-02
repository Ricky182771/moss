# Historial

Qué se hizo y en qué orden. El detalle de cada paso está en su PR y en `git log`; lo que ve quien usa Moss, en [CHANGELOG.md](../CHANGELOG.md).

| Hito | Contenido |
|---|---|
| 1 | Núcleo: petición simple, errores tipados y configuración |
| 2 | Streaming SSE |
| 3 | Interfaz de terminal con FTXUI |
| 4 | Cancelación, scroll y recorte del historial |
| 5 | Conversaciones guardadas y markdown |
| — | F2 (proveedor, temas, instrucciones del sistema), `/buscar`, copiar, guardar y exportar, menú de `/` |
| W1 | Windows: capa de plataforma y CI |
| — | Caja de varias líneas, pegado entre corchetes y ajuste de línea |
| W2a | Windows: símbolos sencillos y ratón en conhost |
| W2b | Modo portable y ZIP de Windows |
| R0 | `Session`: la lógica de la app, sin FTXUI |
| R1 | `moss-rpc` con chat |
| R2 | RPC: conversaciones, comandos y bloques |
| R3 | RPC: configuración y modelos |
| R5 | `moss-rpc` en Windows |
| M0 | El proyecto pasa a llamarse Moss |
| M5 | `/model` y varios endpoints personalizados |
| M2 | Ajustes por modelo (razonamiento, temperatura, JSON avanzado) |
| M3 | Pensamiento visible |
| M1 | Renombrar, exportar y borrar desde la barra |
| G1 | GUI en Flutter: esqueleto y chat |
| G2 | GUI: Opciones, Buscar chats y menús |
| G3 | GUI: Configuración |
| R6 | Lo que la GUI había copiado a Dart pasa al protocolo |
| G6 | GUI en Windows |
| G5a | Paquetes de Linux |
| G5b | ZIP oficial de Windows, con curl estático y Schannel |
| C0 | Moss Code: tool calling en el núcleo |
| C1 | Moss Code: el motor y `moss code -p` |
| C2 | Moss Code: la pantalla |
| C3 | Moss Code: editar, permisos y `/deshacer` |
| C4 | Moss Code: comandos en Linux, con aislamiento |
| C5 | Moss Code: sesiones y contexto |
| L1 | Limpieza del repositorio y documentación nueva |
| S1 | API keys en el llavero del sistema (Secret Service y DPAPI) |

Pendiente, sin fecha: W3 (Windows Terminal en el ZIP, compilación cruzada desde Fedora) y C6–C7 ([18-moss-code.md](18-moss-code.md#13-lo-que-sigue)).
