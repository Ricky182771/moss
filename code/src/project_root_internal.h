#ifndef CHATBOT_CODE_SRC_PROJECT_ROOT_INTERNAL_H
#define CHATBOT_CODE_SRC_PROJECT_ROOT_INTERNAL_H

// Lo que comparten project_root_posix.cpp y project_root_windows.cpp al escribir y borrar; está en
// project_root.cpp. shown es la ruta ya recortada y escapada.

#include "chatbot/code/project_root.h"

#include <string>
#include <string_view>

namespace chatbot::code {

[[nodiscard]] PathError changed_error(std::string_view shown);
[[nodiscard]] PathError exists_error(std::string_view shown);
[[nodiscard]] PathError directory_error(std::string_view shown);
/// Un tramo de la ruta cambió (un enlace, otra carpeta) entre resolverla y usarla.
[[nodiscard]] PathError moved_error(std::string_view shown);

/// Nombre al azar para el temporal de write_file ("~1f0c…"), corto: en Windows, la ruta del archivo
/// puede estar ya cerca de MAX_PATH.
[[nodiscard]] std::string temporary_name();

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_PROJECT_ROOT_INTERNAL_H
