# CopperCube AngelScript for JetBrains IDEs

This is an installable IntelliJ Platform plugin. It keeps the IDE layer small: the official IntelliJ Platform LSP API launches the bundled C++ AngelScript LSP worker over stdio, and the TextMate Bundles plugin loads the bundled grammar for AngelScript and API declaration files. No LSP4IJ installation, Node runtime, game process, manually started worker, or TCP port is required.

## Requirements

- A commercial JetBrains IDE whose IntelliJ Platform build provides the official LSP API (for example, CLion or IntelliJ IDEA Ultimate; targeted at 2026.2 / build 262 or newer). IntelliJ IDEA Community and Android Studio do not provide this API.
- The bundled TextMate Bundles plugin enabled.
- Windows x64 for the currently bundled native executable.

## Build and install

Build the C++ worker from the tooling repository root; the customized AngelScript sources,
ScriptBuilder, and jsonxx are included under `angelscript-lsp/third_party/`. No game checkout is
needed. Use the Visual Studio command environment if MSVC cannot find standard library headers:

```powershell
cmd /c 'call "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\VsDevCmd.bat" -no_logo -arch=x64 -host_arch=x64 && cmake -S . -B cmake-build-debug -DANGELSCRIPT_LSP_COPY_WORKER_TO_EXTENSION=OFF && cmake --build cmake-build-debug --target AngelscriptLspWorker --config Debug'
```

The game project does not configure the worker. Native worker tests are also available from the
tooling build through CTest, and the game-specific `as.predefined` file is not required to build
or package the plugin.

Build the plugin from the tooling repository root (requires Gradle and JDK 21):

```powershell
gradle -p angelscript-jetbrains/plugin buildPlugin
```

Gradle copies the worker from the tooling-root `cmake-build-debug` output and loads TextMate
resources from the sibling VS Code plugin before packaging. If the worker was
built elsewhere, pass `-PangelscriptWorker=<absolute-path>`. The ZIP is written to
`angelscript-jetbrains/plugin/build/distributions/`.

Install the ZIP through **Settings | Plugins | Install Plugin from Disk...**, enable **CopperCube AngelScript**, and open an `.as` or `.asc` file. The official LSP integration starts the bundled worker on demand for the project and the platform stops it with the project; disabling or uninstalling this plugin disables the integration. Syntax highlighting is registered by the bundled TextMate grammar and does not depend on the language server responding.

## Features

- AngelScript compiler diagnostics for configured workspace modules, including unsaved document overlays.
- Native and script symbol completion, hover, and source-backed go-to-definition.
- Document and workspace symbols.
- AngelScript TextMate syntax highlighting.
- Native API declarations are configured per workspace through one or more `apiDirectories` entries. The worker automatically discovers `.asworkspace`, `.asproject`, or `angelscript.workspace.json` at the workspace root, so VS Code and JetBrains use the same project configuration without plugin-specific settings.

Example workspace configuration:

```json
{
  "apiDirectories": ["as.predefined", "plugins/plugin.predefined"],
  "modules": [
    { "name": "engine", "path": "scripting/Engine" },
    { "name": "game", "paths": ["scripting/shared", "scripting/game"], "dependsOn": ["engine"] },
    { "name": "plugin1", "path": "plugins/plugin1", "dependsOn": ["engine"] }
  ]
}
```

Restart the AngelScript language server after changing this file. The native worker also accepts `projectFile` in direct analysis requests when a non-default manifest path is required.

The C++ protocol implementation and its standalone tests travel with the tooling tree in
`angelscript-lsp/`; its tests use the local fixtures bundled under that directory rather than
game framework scripts.
The current worker uses a small lexical fallback for source
locations during incomplete edits; suggestions and receiver/type matching are best-effort, not
a full semantic language frontend. Analysis runs synchronously in the worker process and may
take time for large workspaces.

## Proof-of-concept status

This is a proof of concept, not a product release. IntelliJ plugin descriptors and the Gradle plugin format require a version string; `0.1.0-dev` is held static and should not be incremented for routine changes. The VS Code package version is also intentionally not changed. The plugin has not been built or tested in an interactive JetBrains IDE in this environment because Gradle is unavailable.