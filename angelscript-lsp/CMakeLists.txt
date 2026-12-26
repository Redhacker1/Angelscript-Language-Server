set(ANGELSCRIPT_LSP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
set(ANGELSCRIPT_LSP_THIRD_PARTY "${ANGELSCRIPT_LSP_ROOT}/third_party")
set(ANGELSCRIPT_LSP_ANGELSCRIPT_ROOT
    "${ANGELSCRIPT_LSP_THIRD_PARTY}/angelscript/sdk/angelscript")

if(MSVC AND CMAKE_CL_64)
    enable_language(ASM_MASM)
endif()

set(AS_DISABLE_INSTALL ON CACHE BOOL "Disable AngelScript installation for the standalone LSP build" FORCE)
add_subdirectory(
    "${ANGELSCRIPT_LSP_ANGELSCRIPT_ROOT}/projects/cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/_deps/angelscript")

include("${ANGELSCRIPT_LSP_ROOT}/compiler/ConfigureLspEngine.cmake")

option(ANGELSCRIPT_LSP_ENABLE_PARSER_ADAPTER
    "Select the version-pinned AngelScript parser before the tolerant token parser fallback" ON)

add_library(AngelscriptLspCore STATIC
    worker.cpp
    path_utils.cpp
    lsp_document_store.cpp
    lsp_symbol_index.cpp
    lsp_protocol.cpp
    analysis_engine.cpp
    analysis_json.cpp
    compiler/analysis_ir.cpp
    compiler/conversion_classifier.cpp
    compiler/bytecode_references.cpp
    compiler/parser_adapter.cpp
    compiler/lexical_symbols.cpp
    reflection_symbols.cpp
    compiler/source_index.cpp
    compiler/source_structure.cpp
    features/document_symbols.cpp
    features/document_links.cpp
    features/text_document.cpp
    features/semantic_tokens.cpp
    features/folding_ranges.cpp
    features/signature_help.cpp
    features/selection_ranges.cpp
    lsp_server.cpp
    lsp_document_store.h
    lsp_symbol_index.h
    lsp_server.h
    analysis.h
    analysis_engine.h
    third_party/scripthelper_config.cpp
    "${ANGELSCRIPT_LSP_THIRD_PARTY}/ScriptBuilder/scriptbuilder.cpp"
    "${ANGELSCRIPT_LSP_THIRD_PARTY}/jsonxx/jsonxx.cc"
)
target_include_directories(AngelscriptLspCore PUBLIC
    "${ANGELSCRIPT_LSP_ROOT}"
    "${ANGELSCRIPT_LSP_ROOT}/compiler"
    "${ANGELSCRIPT_LSP_THIRD_PARTY}"
    "${ANGELSCRIPT_LSP_THIRD_PARTY}/ScriptBuilder"
    "${ANGELSCRIPT_LSP_THIRD_PARTY}/jsonxx"
    "${ANGELSCRIPT_LSP_ANGELSCRIPT_ROOT}/include"
    PRIVATE "${ANGELSCRIPT_LSP_ANGELSCRIPT_ROOT}/source"
)
target_link_libraries(AngelscriptLspCore PUBLIC AngelscriptLspEngine)
if(ANGELSCRIPT_LSP_ENABLE_PARSER_ADAPTER)
    target_compile_definitions(AngelscriptLspCore PRIVATE ANGELSCRIPT_LSP_ENABLE_PARSER_ADAPTER=1)
endif()

add_executable(AngelscriptLspWorker worker_main.cpp)
target_link_libraries(AngelscriptLspWorker PRIVATE AngelscriptLspCore)
set_target_properties(AngelscriptLspWorker PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools/angelscript-lsp")
foreach(config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set_target_properties(AngelscriptLspWorker PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${config} "${CMAKE_BINARY_DIR}/tools/angelscript-lsp")
endforeach()

if(WIN32)
    target_compile_definitions(AngelscriptLspCore PRIVATE NOMINMAX)
    target_compile_definitions(AngelscriptLspWorker PRIVATE NOMINMAX)
    target_link_libraries(AngelscriptLspCore PRIVATE ws2_32)
endif()

option(ANGELSCRIPT_LSP_COPY_WORKER_TO_EXTENSION "Stage the built LSP worker in the VS Code extension" ON)
if(ANGELSCRIPT_LSP_COPY_WORKER_TO_EXTENSION)
    add_custom_command(TARGET AngelscriptLspWorker POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/../angelscript-vscode/bin/windows-x64"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:AngelscriptLspWorker>"
            "${CMAKE_CURRENT_SOURCE_DIR}/../angelscript-vscode/bin/windows-x64/AngelscriptLspWorker.exe"
        VERBATIM
    )
endif()

if(BUILD_TESTING)
    add_subdirectory(test)
endif()