# La línea de comandos de moss con el ejecutable real (cmake -P, sin red).
#
#   -DCHATBOT=<ruta del ejecutable> -DWORK=<carpeta de trabajo>
#
# - --help: 0 con el uso. Argumento desconocido: 2 con el uso.
# - moss code sin -p y sin terminal ni configuración: 1 (sin Moss Code, 69); con -p sin texto: 2.

foreach(variable CHATBOT WORK)
    if(NOT DEFINED ${variable})
        message(FATAL_ERROR "Falta -D${variable}=...")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
get_filename_component(name "${CHATBOT}" NAME)
set(empty_path "${WORK}/vacia")
file(MAKE_DIRECTORY "${empty_path}")

# Copia moss a WORK/<folder> y regresa la ruta de la copia.
function(copy_chatbot folder out_var)
    file(MAKE_DIRECTORY "${WORK}/${folder}")
    file(COPY "${CHATBOT}" DESTINATION "${WORK}/${folder}")
    set(${out_var} "${WORK}/${folder}/${name}" PARENT_SCOPE)
endfunction()

# Corre program con PATH=path y el resto de los argumentos; deja status, out
# y err en el padre.
function(run program path)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "PATH=${path}" --unset=XDG_CONFIG_HOME
            "HOME=${WORK}/home" CHAT_KEY_STORE=file "${program}" ${ARGN}
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error)
    set(status "${result}" PARENT_SCOPE)
    set(out "${output}" PARENT_SCOPE)
    set(err "${error}" PARENT_SCOPE)
endfunction()

function(expect what expected)
    if(NOT status STREQUAL "${expected}")
        message(FATAL_ERROR "${what}: se esperaba el código ${expected} y fue ${status}\n"
                            "stdout:\n${out}\nstderr:\n${err}")
    endif()
endfunction()

function(expect_text what haystack needle)
    string(FIND "${haystack}" "${needle}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "${what}: no aparece \"${needle}\" en:\n${haystack}")
    endif()
endfunction()

if(NOT DEFINED BUILD_CODE)
    set(BUILD_CODE OFF)
endif()

if(CMAKE_HOST_WIN32)
    # Con el PATH de siempre: sin él, moss.exe no encuentra las DLL de MSYS2.
    copy_chatbot(windows moss)
    execute_process(COMMAND "${moss}" --nada RESULT_VARIABLE status OUTPUT_VARIABLE out
                    ERROR_VARIABLE err)
    expect("Windows" 2)
    expect_text("Windows" "${err}" "argumento desconocido: --nada")
    return()
endif()

# --help y argumento desconocido.
copy_chatbot(solo moss)
run("${moss}" "${empty_path}" --help)
expect("--help" 0)
expect_text("--help" "${out}" "moss code [carpeta]")
run("${moss}" "${empty_path}" --nada)
expect("argumento desconocido" 2)
expect_text("argumento desconocido" "${err}" "argumento desconocido: --nada")
expect_text("argumento desconocido" "${err}" "Uso:")

# moss code: sin red ni configuración. Sin -p es la pantalla: sin terminal y sin key ni modelo,
# el error de configuración antes de abrirla (1), como el chat; -p sin texto es uso incorrecto.
# Sin Moss Code en la compilación, 69.
copy_chatbot(code moss)
run("${moss}" "${empty_path}" code)
if(BUILD_CODE)
    expect("code sin -p" 1)
    expect_text("code sin -p" "${err}" "[error de configuración]")
else()
    expect("code sin Moss Code" 69)
    expect_text("code sin Moss Code" "${err}" "Moss Code no está incluido en esta compilación.")
endif()
run("${moss}" "${empty_path}" code -p)
expect("code -p sin texto" 2)
expect_text("code -p sin texto" "${err}" "-p necesita un texto.")

message(STATUS "línea de comandos: bien")
