# AngelScript Language Server

This package provides a native C++ AngelScript LSP worker. The VS Code and JetBrains plugins launch the worker directly over stdio, so LSP framing, compilation, reflection and editor requests run in one native process without requiring the game.

## Architecture and embedding

`lsp_server.cpp` owns the native editor-facing LSP lifecycle, workspace configuration, analysis scheduling, and request dispatch. `lsp_document_store.cpp` owns open-document overlays and cached source indexes; `lsp_symbol_index.cpp` provides stable-offset exact and substring symbol lookup. Focused modules under `features/` compute document-symbol outlines, signature help, folding ranges, and selection ranges from indexed source and resolved symbol inputs. `lsp_protocol.cpp` owns framing, JSON-RPC envelopes, and advertised capabilities; `path_utils.cpp` provides shared platform-aware path identity. AngelScript's compiler and reflection APIs provide the primary analysis. The VS Code and JetBrains plugins are process-launch and configuration adapters, not duplicate language services.

The source structure model exposes one provider interface for engine-backed parsing and tolerant token recovery. Engine-first parsing is enabled by default; set `ANGELSCRIPT_LSP_ENABLE_PARSER_ADAPTER=OFF` at CMake configure time to use only the token parser. The shared model carries owned namespace/type/function scopes, global and local declarations, calls and argument ranges; outlines, local navigation/completion, signature-help argument tracking, semantic declaration roles, folding, and selection ranges query that model without selecting parser-specific behavior. Engine facts are supplemented by conservative token recovery when needed, including after incomplete edits. Syntax structure does not resolve expression types, select overloads, or establish safe cross-file symbol identity, so reflection remains primary for semantic features and rename remains conservative. The engine adapter is coupled to the vendored engine's internal C++ layout, and its successful parse is superficial syntax parsing, not semantic validation; the two paths are not full-grammar equivalents, especially for ambiguous or incomplete declarations.

`worker_main.cpp` accepts `--stdio` and implements LSP `Content-Length` framing through the protocol component.

The native server maintains a standalone AngelScript analysis engine on a background worker, applies open-buffer overlays, and uses AngelScript compilation and reflection. It does not construct or link the CopperCube runtime, execute edited script code, or depend on game-native registration callbacks. TextMate highlighting remains a fallback bundled separately by each plugin. Semantic
tokens are served by this worker and classify identifiers from AngelScript reflection,
including script classes and native interfaces. The `nativeApi` semantic modifier marks
application-registered symbols but not namespaces, so clients can style them separately.

For conversion hints, CMake builds a private AngelScript static library for the LSP targets.
It generates an instrumented compiler translation unit in the build directory from the
checked-in compiler source, validating the expected source anchors before applying the
observer hook. The game targets continue to use the normal AngelScript library, and no
checked-in engine source is modified. The LSP analysis IR currently keeps source units
byte-for-byte and records typed conversion operations with byte offsets; it is a foundation
for future analysis passes, not a complete typed AST, optimizer, or JIT.

## Independent tooling build

The tooling tree can be configured and built without the game checkout. Customized
AngelScript sources, ScriptBuilder, and jsonxx are vendored under `third_party/`; their
source provenance and retained notices are recorded in `third_party/README.md`:

```powershell
cmake -S . -B cmake-build-debug `
  -DANGELSCRIPT_LSP_COPY_WORKER_TO_EXTENSION=OFF
cmake --build cmake-build-debug --target AngelscriptLspWorker --config Debug
ctest --test-dir cmake-build-debug -C Debug --output-on-failure
```

The C++ protocol tests are enabled by default and use installed Catch2 3 when available,
otherwise CMake fetches the pinned Catch2 v3.5.4 source. For offline builds, set
`FETCHCONTENT_SOURCE_DIR_CATCH2` to a local Catch2 checkout. The game project no longer
configures or links the worker or its protocol test target. The Windows extension staging step
is optional, and no project-specific `as.predefined` file is required to build or package the worker.

### Inlay hints

The worker supports LSP `textDocument/inlayHint` and shows compiler-reflected types after
local `auto` declarations in free functions, class methods, constructors, and destructors
(for example, `auto count = 42;` can show `: int`). AngelScript's compiler also reports implicit
conversions while generating code. Conversion hints are intentionally selective: they show potentially
lossy numeric conversions from non-literal expressions (such as an `int` variable converted to
`uint` or `float`), `opImplCast` conversions, and conversions from a derived type to its base class
or implemented interface. Inheritance/interface hints are retained for handle, reference, and value
conversions. Literal-only conversions, safe numeric widening, implicit constructors, `opImplConv`,
and handle/reference adjustments without a type transition are suppressed. Explicit casts are not
repeated. Conversion hints are emitted only for successfully built, current modules with a source
location; failed or stale analysis does not produce them. Auto-type hints likewise require an
unambiguous reflected local type.

### Inferred local hover and completion

Hover on a function-local `auto` declaration shows the compiler-reflected type, and member
completion uses that type for simple receivers and indexed array elements. If an edit makes
a function temporarily uncompilable (for example while typing after `Zarray.`), the worker
may reuse the last successful function-local reflection only when the enclosing function
header and complete local declaration statement are unchanged. Changing the initializer or
function context suppresses that fallback; it is not used for inlay hints. With
`analyzeOnChange` disabled, compiler-local types remain unavailable until analysis runs again.

Building `AngelscriptLspWorker` stages it in the VS Code extension by default. Set
`ANGELSCRIPT_LSP_COPY_WORKER_TO_EXTENSION=OFF` at CMake configure time to disable staging,
for example when building an isolated validation executable without replacing the packaged worker.

### Following a request through the worker

For a first read, follow one document from the editor to the compiler:

1. The server reads framed JSON-RPC messages from standard input and answers editor requests on standard output. `Content-Length` counts UTF-8 bytes, not characters.
2. `initialize` supplies the workspace and settings. Open, change, and close notifications maintain an in-memory overlay, so analysis sees the editor's current text instead of stale disk contents.
3. Analysis creates a standalone AngelScript engine, registers the configured API declarations, and compiles source modules in dependency order. Native registrations use no-op stubs; scripts and global initializers are not executed.
4. Successful compilation provides AngelScript reflection for signatures and types. The server combines that information with its source index to answer diagnostics, completion, hover, navigation, symbols, and semantic-token requests.

The declaration-registration passes in `worker.cpp` are ordered to satisfy dependencies: typedefs first; type declarations next (including template callbacks and interface signatures); template members and funcdefs next; then ordinary object members, synthesized zero-argument factories for newly registered reference types when no registered factory accepts zero arguments, global properties, and global functions. Keep the phases separate when a new declaration kind depends on a type or funcdef being registered first. Object-member splitting and constructor/destructor behavior registration are shared helpers; template-specific duplicate handling remains separate by design.

The analysis engine owns AngelScript registrations and placeholder storage used for global properties. Do not retain reflected AngelScript pointers after the corresponding analysis ends, invoke native stubs, or use placeholder globals as application data. In normal LSP operation the server debounces changes and builds snapshots on a background worker; requests needing current results wait for the applicable snapshot.

When debugging, first check whether the worker initialized, then inspect the reported module diagnostics and configured native API files. A type missing from script compilation usually points to the workspace API configuration or declaration-registration diagnostics; a symbol available in one module but not another may indicate module ordering or visibility rather than a language-server transport problem.

### Non-obvious behavior

- Open buffers are overlays over disk content. Analysis is debounced and runs in the background; requests that require current compiler data may wait for it.
- AngelScript diagnostic columns count UTF-8 bytes. LSP positions default to UTF-16 code units and use UTF-8 bytes when negotiated by the client; the adapter converts compiler ranges and editor positions accordingly.
- Lexical features share one AngelScript `ParseToken` pass to classify tokens and, where needed, produce a comment/string-masked source view; this keeps heredocs and numeric values intact while preserving byte offsets and line breaks. References and rename match compiler-classified identifier tokens, so numeric literal fragments are not treated as names, and rename accepts only a replacement that is exactly one AngelScript identifier token. A small tolerant source parser still identifies declarations and scopes in incomplete buffers; it complements compiler reflection rather than attempting to duplicate the full AngelScript grammar.
- AngelScript reflection supplies signatures, native provenance, and compiled function-local and parameter types (including `auto`). The source index associates those types with their enclosing functions; for incomplete edits, hover and completion may reuse a previous successful local type only when the function header and full local declaration statement still match. This fallback is withheld for inlay hints and when analysis is disabled or the declaration context changed. Unqualified members are limited to the enclosing class; completion, hover, and semantic tokens resolve simple dot receivers and array elements against their type, and `::` members against their qualifier. Unknown or ambiguous receivers are not matched to arbitrary same-named members. This is not a full AngelScript expression parser: chained calls and other complex receivers may remain unresolved, and built-ins without source locations have no invented definition target.
- Reflection is request-scoped. A failed module has no usable AngelScript reflection, dependent modules are skipped to limit diagnostic cascades, and independent modules may still be analyzed. Lexical indexing can still offer incomplete-edit assistance but does not make that failed module semantically valid.

### Standard editor features

The worker advertises declaration and type-definition navigation, interface implementation lookup, call and type hierarchies, `prepareRename`, formatting and range formatting, quick-fix code actions for supported compiler-observed scalar conversions, include document links, completion-item resolution, and semantic-token range and delta requests. Formatting is deliberately conservative: it adjusts indentation from parsed braces while leaving token text, comments, strings, line endings, and other spacing unchanged. Conversion quick fixes are limited to a single identifier or numeric literal and scalar targets for which the source expression was observed by the compiler; ambiguous or unsupported expressions receive no action.

Hierarchy and cross-reference results require successful compiler analysis and can be incomplete for failed modules or references the compiler snapshot could not resolve. Include links are emitted only for existing paths relative to the including file. Semantic-token deltas use a bounded per-session result cache; an expired or unknown result ID receives a full response. Initialization prefers the first `workspaceFolders` entry over `rootUri` and the deprecated `rootPath`; analysis configuration still models one workspace root, so additional workspace folders are not independently analyzed.

## Build the standalone worker

On Windows, start the Visual Studio command-line environment first if MSVC cannot find standard-library headers:

```powershell
cmd /c 'call "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\VsDevCmd.bat" -no_logo -arch=x64 -host_arch=x64 && cmake -S . -B cmake-build-debug && cmake --build cmake-build-debug --target AngelscriptLspWorker --config Debug'
```

Run the C++ LSP worker directly from VS Code or a JetBrains plugin with `--stdio`. To smoke-test it from a terminal, run:

```powershell
.\cmake-build-debug\tools\angelscript-lsp\AngelscriptLspWorker.exe --stdio
```


## Native API declarations

Native declaration inputs are workspace-level configuration. Specify one or more files or directories with `apiDirectories`; each may be a `.predefined`, `.asapi`, `.asconfig`, `.as`, or `.asc` file/folder. The worker does not embed CopperCube native APIs; `as.predefined` is one possible project-supplied API contract, not a global worker default.

Generated declaration files may mark native type semantics with `[as_value]`, `[as_pod]`, `[as_gc]`, `[as_nohandle]`, `[as_scoped]`, `[as_template]`, `[as_ashandle]`, and `[as_implicit_handle]`. These are the object flags that affect script type checking and handle/ownership syntax; application ABI and internal script bookkeeping flags are intentionally not exported. Constructors and `op*` operator methods remain ordinary declarations and are read directly from the file.

The worker parses legacy declaration files and registers supported native globals, funcdefs, enums, interfaces, object types, methods, and template declarations with no-op native stubs. A `.asconfig` file can instead contain the public AngelScript 2.39.0 `WriteConfigToStream` format; the matching `ConfigEngineFromStream` helper restores the exported compile-time interface without application callbacks. Template callbacks and string factories still require implementations the standalone worker does not have, so configurations that need them are reported as unsupported. These registrations are compile-only: scripts are never executed, global initializers are disabled, and placeholder native functions have no runtime behavior. Keep `as.predefined` comprehensive and synchronized with the engine; generation remains an application-side concern and is not compiled into the standalone worker.

## Workspace and project modules

The worker can discover a project manifest without plugin-specific logic. It checks the workspace root for `.asworkspace`, `.asproject`, and `angelscript.workspace.json` (in that order), or accepts an explicit `projectFile` in a direct analysis request. These files contain JSON and are intentionally editor-agnostic:

```json
{
  "apiDirectories": ["as.predefined"],
  "modules": [
    { "name": "engine", "paths": ["scripting/Engine"] },
    { "name": "game", "paths": ["scripting/shared", "scripting/game"], "dependsOn": ["engine"] },
    { "name": "plugins", "path": "plugins", "dependsOn": ["game"] },
    { "name": "mods", "path": "mods", "dependsOn": ["game"] }
  ]
}
```

`path` is shorthand for one source directory; `paths` allows a module to combine directories. `dependsOn` controls compilation order and validates unknown dependencies and cycles. VS Code and JetBrains only need to provide the workspace root; the native worker owns manifest discovery and module ordering. Explicit LSP settings still take precedence over the discovered manifest.

With no explicit `angelscript.modules` setting or project manifest, analysis recursively compiles supported AngelScript files below the workspace root as one `workspace` module. This makes the worker independent of any repository layout. Define a custom module graph when separate compilation units or dependency ordering are required:

```json
{
  "angelscript.apiDirectories": ["as.predefined"],
  "angelscript.modules": [
    { "name": "engine", "path": "scripting/Engine" },
    { "name": "game", "paths": ["scripting/shared", "scripting/game"], "dependsOn": ["engine"] },
    { "name": "plugin1", "path": "plugins/plugin1", "dependsOn": ["engine"] },
    { "name": "mod1", "path": "mods/mod1", "dependsOn": ["game"] }
  ]
}
```

Each module is compiled as a separate AngelScript module in dependency order. A dependency controls build order; it does not merge modules or automatically expose every non-shared symbol from one module to another. Put folders that must compile with shared source declarations together in a module's `paths` list. AngelScript's shared entities remain subject to the language's matching declaration rules.

## Optional VS Code settings

The VS Code extension exposes these workspace settings. The legacy `coppercubeAngelScript.*` names remain supported; at the same scope an explicitly configured `angelscript.*` value takes precedence.

- `angelscript.apiDirectories` and `angelscript.modules` configure declaration inputs and module layout.
- `angelscript.analyzeOnChange` defaults to `true`. Set it to `false` for large workspaces to avoid compilation after edits; analysis still runs when a document is opened, saved, or workspace files change. After an edit, compiler-local types are withheld until analysis runs again, so `auto` receivers may temporarily be unresolved.
- `angelscript.enableDiagnostics` defaults to `true`. Disable it when compiler diagnostics are noisy; completion, symbols, and navigation remain available.
- `angelscript.maxCompletionItems` defaults to `500` and can be reduced for very large APIs.

The native worker debounces edits and analyzes on a background thread. Disabling `analyzeOnChange` reduces compilation further.

## Language features and boundaries

- TextMate provides baseline syntax highlighting, including both keywords in `using namespace`. Semantic tokens classify script and native symbols and apply `nativeApi` to registered API types, functions, members, and globals, but not namespaces. Actual colors depend on the editor and theme.
- Diagnostics come from real AngelScript preprocessing and compilation in the standalone worker, using open buffers as overlays.
- Completion requests are triggered while typing identifier characters as well as after `.`, `:`, and `@`; returned edits replace the current identifier prefix. Completion and hover prefer signatures and types reflected from AngelScript's native registrations and successfully built modules, with a tolerant source index for locations, lexical scopes, and incomplete edits. Member completion and hover resolve simple receivers and array elements against reflected or source types; member completion includes inherited members, while unqualified completion includes substring matches, AngelScript keywords, and ranks matching prefixes and compatible return types first. When the client supports snippets, callable completions include parameter placeholders and closing parentheses unless a call parenthesis is already present. Adjacent `///`, `//!`, `/** ... */`, and `/*! ... */` comments are attached to hover and completion items using the client's supported markup format when a declaration source is available, including configured native API files. Results capped by `maxCompletionItems` are marked incomplete. Signature help lists callable overloads for the resolved receiver, reports each overload's parameter labels, and tracks the active argument across nested calls. Go-to-definition applies a class-owner filter to unqualified references; arbitrary receiver expressions are not fully type-inferred. Go-to-definition uses reflected declaration positions where available and indexed source locations otherwise; declarations without source locations are not given invented targets.
- References and rename include open buffers and closed files from the analyzed module graph; document highlights operate on the current document. They ignore comments and strings. Rename validates the replacement as one AngelScript identifier token and returns a multi-file workspace edit.
- Document and workspace symbols combine AngelScript reflection with the source index. Document outlines nest declarations under namespace, type, and function scopes when the client supports hierarchical document symbols; clients without that capability receive flat symbol information with container names. Open or incomplete scopes extend to the document boundary. If a module fails to compile, its reflection is unavailable; modules depending on it are skipped for that request to avoid cascaded diagnostics, while independent modules are still analyzed.
- The worker analyzes the standalone engine plus exported API declarations, not registrations added dynamically by a running game or plugin process.

## Tests

From the tooling repository root, build and run the standalone tests:

```powershell
cmake --build cmake-build-debug --target AngelscriptLspWorker AngelscriptLspTests --config Debug
ctest --test-dir cmake-build-debug -C Debug -R AngelscriptLspTests --output-on-failure
node --test angelscript-vscode/extension.test.js
```

`AngelscriptLspTestDiscovery` checks that every Catch2 test name appears on one line in the
default listing. Keep test case names short enough to avoid wrapping; some IDE Catch2 runners
cannot associate wrapped names with results and leave tests appearing stopped.

An opt-in generated-workspace benchmark measures startup through the first completion response:

```powershell
node angelscript-lsp\benchmarks\large_workspace.js cmake-build-debug\tools\angelscript-lsp\AngelscriptLspWorker.exe
```

Optional numeric arguments set the number of native API functions and source files (defaults:
3,000 and 100). Compare timings on the same machine and build configuration; they are not a test threshold.

Run `git diff --check` after editing to catch whitespace errors.

## JetBrains IDE prototype

The installable IntelliJ Platform plugin and build instructions are in `angelscript-jetbrains/plugin/`. It uses the official IntelliJ Platform LSP API, bundles the native worker and TextMate grammar, and starts the worker when an AngelScript file is opened.
