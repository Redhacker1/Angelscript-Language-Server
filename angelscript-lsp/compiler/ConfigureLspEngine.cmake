if(TARGET angelscript)
	set(ANGELSCRIPT_LSP_BASE_TARGET angelscript)
elseif(TARGET Angelscript)
	set(ANGELSCRIPT_LSP_BASE_TARGET Angelscript)
else()
	message(FATAL_ERROR "AngelScript must be configured before the LSP compiler variant.")
endif()

get_filename_component(ANGELSCRIPT_LSP_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
get_target_property(ANGELSCRIPT_LSP_ENGINE_SOURCE_DIR ${ANGELSCRIPT_LSP_BASE_TARGET} SOURCE_DIR)
get_target_property(ANGELSCRIPT_LSP_SOURCES ${ANGELSCRIPT_LSP_BASE_TARGET} SOURCES)
if(NOT ANGELSCRIPT_LSP_ENGINE_SOURCE_DIR OR NOT ANGELSCRIPT_LSP_SOURCES)
	message(FATAL_ERROR "Could not inspect the configured AngelScript source list for the LSP compiler variant.")
endif()

set(ANGELSCRIPT_LSP_GENERATED_COMPILER
	"${CMAKE_CURRENT_BINARY_DIR}/compiler/as_compiler_lsp.cpp")
set(ANGELSCRIPT_LSP_ORIGINAL_COMPILER
	"${ANGELSCRIPT_LSP_ENGINE_SOURCE_DIR}/../../source/as_compiler.cpp")
get_filename_component(ANGELSCRIPT_LSP_ORIGINAL_COMPILER "${ANGELSCRIPT_LSP_ORIGINAL_COMPILER}" ABSOLUTE)
add_custom_command(
	OUTPUT "${ANGELSCRIPT_LSP_GENERATED_COMPILER}"
	COMMAND "${CMAKE_COMMAND}"
		"-DINPUT=${ANGELSCRIPT_LSP_ORIGINAL_COMPILER}"
		"-DOUTPUT=${ANGELSCRIPT_LSP_GENERATED_COMPILER}"
		-P "${ANGELSCRIPT_LSP_ROOT}/compiler/GenerateInstrumentedCompiler.cmake"
	DEPENDS
		"${ANGELSCRIPT_LSP_ORIGINAL_COMPILER}"
		"${ANGELSCRIPT_LSP_ROOT}/compiler/GenerateInstrumentedCompiler.cmake"
	VERBATIM
)

set(ANGELSCRIPT_LSP_VARIANT_SOURCES)
set(ANGELSCRIPT_LSP_REPLACED_COMPILER FALSE)
foreach(source IN LISTS ANGELSCRIPT_LSP_SOURCES)
	if(source MATCHES "as_compiler[.]cpp$")
		list(APPEND ANGELSCRIPT_LSP_VARIANT_SOURCES "${ANGELSCRIPT_LSP_GENERATED_COMPILER}")
		set(ANGELSCRIPT_LSP_REPLACED_COMPILER TRUE)
	elseif(IS_ABSOLUTE "${source}")
		list(APPEND ANGELSCRIPT_LSP_VARIANT_SOURCES "${source}")
	else()
		list(APPEND ANGELSCRIPT_LSP_VARIANT_SOURCES "${ANGELSCRIPT_LSP_ENGINE_SOURCE_DIR}/${source}")
	endif()
endforeach()
if(NOT ANGELSCRIPT_LSP_REPLACED_COMPILER)
	message(FATAL_ERROR "The configured AngelScript target does not contain as_compiler.cpp.")
endif()

add_library(AngelscriptLspEngine STATIC ${ANGELSCRIPT_LSP_VARIANT_SOURCES})
target_include_directories(AngelscriptLspEngine
	PUBLIC
		"$<TARGET_PROPERTY:${ANGELSCRIPT_LSP_BASE_TARGET},INTERFACE_INCLUDE_DIRECTORIES>"
		"${ANGELSCRIPT_LSP_ENGINE_SOURCE_DIR}/../../source"
	PRIVATE "${ANGELSCRIPT_LSP_ROOT}/compiler"
)

foreach(property COMPILE_DEFINITIONS COMPILE_OPTIONS)
	get_target_property(values ${ANGELSCRIPT_LSP_BASE_TARGET} ${property})
	if(values)
		if(property STREQUAL "COMPILE_DEFINITIONS")
			target_compile_definitions(AngelscriptLspEngine PRIVATE ${values})
		else()
			target_compile_options(AngelscriptLspEngine PRIVATE ${values})
		endif()
	endif()
endforeach()

get_target_property(ANGELSCRIPT_LSP_LINK_LIBRARIES ${ANGELSCRIPT_LSP_BASE_TARGET} LINK_LIBRARIES)
foreach(library IN LISTS ANGELSCRIPT_LSP_LINK_LIBRARIES)
	if(library STREQUAL "Threads::Threads")
		if(TARGET Threads::Threads)
			target_link_libraries(AngelscriptLspEngine PRIVATE Threads::Threads)
		elseif(NOT WIN32)
			message(FATAL_ERROR "AngelScript requires Threads::Threads, but CMake did not provide that target.")
		endif()
	else()
		target_link_libraries(AngelscriptLspEngine PRIVATE "${library}")
	endif()
endforeach()