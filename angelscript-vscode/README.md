# CopperCube AngelScript for VS Code

Provides AngelScript syntax highlighting plus diagnostics, completion, hover, go-to-definition, type inlay hints, document symbols, and workspace symbols. The extension is a thin VS Code client that launches the bundled C++ AngelScript LSP worker directly over stdio; no Node server or separately started TCP worker is required. The executable currently targets Windows x64, and the game does not need to be running.

## Build and install

Configure the worker from the tooling repository root. The customized AngelScript sources,
ScriptBuilder, and jsonxx are included in the tooling tree, so this build does not require the
game checkout. If MSVC cannot locate standard-library headers, run this from PowerShell with
the Visual Studio command environment:

```powershell
cmd /c 'call "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\VsDevCmd.bat" -no_logo -arch=x64 -host_arch=x64 && cmake -S . -B cmake-build-debug -DANGELSCRIPT_LSP_COPY_WORKER_TO_EXTENSION=OFF && cmake --build cmake-build-debug --target AngelscriptLspWorker --config Debug'
```

The game CMake build does not configure or depend on the language server. CMake enables the
standalone native protocol tests by default; an installed Catch2 3 is used when available, or
the pinned Catch2 v3.5.4 source is fetched. For offline builds, pass
`-DFETCHCONTENT_SOURCE_DIR_CATCH2=<local-Catch2-checkout>`.

For extension development, open `angelscript-vscode` (or `tools/angelscript-vscode` in the
game checkout), run `npm install`, and press `F5` to launch an Extension Development Host.
The extension starts the native worker when an AngelScript file activates the LSP; disabling
the extension stops it. Run the packaging commands from the extension directory:

```powershell
npm install
npm test
npx vsce package --allow-missing-repository
code --install-extension .\coppercube-angelscript-0.5.1.vsix
```

Packaging runs `vscode:prepublish`, which copies `AngelscriptLspWorker.exe` into `bin/windows-x64/`. The package manifest's required version field is intentionally held at its current proof-of-concept value rather than incremented for these changes. Open the game repository root or the extracted tooling root as the first workspace folder and use the `AngelScript` language mode for `.as` and `.asc` files.

The packaging script compares `cmake-build-debug` and `cmake-build-release` worker executables by modification time and selects the newer one (debug wins if their timestamps tie). Only when neither exists does it check `build`, `out/build/x64-debug`, and `out/build/x64-release`, in that order; each path ends with `tools/angelscript-lsp/AngelscriptLspWorker.exe`. All build paths and the staged worker are resolved relative to the tooling root. Set `ANGELSCRIPT_LSP_WORKER` to an executable path to select a different build; an invalid override fails instead of silently selecting another binary. The game-specific `as.predefined` file is never bundled automatically; configure API directories in the project workspace instead. If no worker is found, build the `AngelscriptLspWorker` CMake target or set that override, then rerun packaging.

## Native API declarations

Put exported AngelScript declarations in `.predefined`, `.asapi`, `.as`, or `.asc` files and configure them with `coppercubeAngelScript.apiDirectories` or the workspace manifest. The extension does not bundle project-specific API declarations, so this setting defaults to an empty list. The C++ worker registers supported exported declarations with no-op stubs for compilation; it never executes script code or global initializers. Keep exports current when native registrations change. Use the `AngelScript: Manage Native API Directories` command to pick files and folders, remove old paths, or clear the workspace override. The setting is also available in the graphical VS Code Settings page.

## Workspace module configuration

By default, the worker uses a discovered workspace manifest or analyzes supported scripts below the workspace root as one module. To configure folders as named modules, use `AngelScript: Manage Script Modules` or the `coppercubeAngelScript.modules` setting in the graphical VS Code Settings page. The command provides folder pickers and dependency selection, and can add, edit, remove, or reset modules without manually editing JSON.

The repository's `scripting/.vscode/settings.json` mirrors the runtime module layout: `scripting/Engine` builds as `ASRuntimeHelpers`, then `scripting/shared` and `scripting/game` compile together as `game`, which depends on `ASRuntimeHelpers`. `NativeAPI` remains the configured native declaration directory. Runtime scripting does not build the `mods` folder as a separate module, so it is intentionally not included in this workspace graph.

An explicitly configured module list replaces the discovered or default layout. An empty list defers to the workspace manifest or default discovery. `dependsOn` controls compilation order; AngelScript modules remain separate, so it does not automatically make every non-shared symbol visible across module boundaries. Put folders that need to compile as one module in that module's folder selection.

## Settings and behavior

| Setting | Default | Description |
| --- | --- | --- |
| `angelscript.apiDirectories` | `[]` | Workspace-relative native declaration files or folders; supply the API declarations appropriate for the current project. |
| `angelscript.modules` | `[]` | Optional module definitions; an empty list uses the workspace manifest or default workspace module. |
| `angelscript.analyzeOnChange` | `true` | Re-analyze after edits; disable for large workspaces and analyze on save instead. |
| `angelscript.enableDiagnostics` | `true` | Publish compiler diagnostics while keeping other language features available. |
| `angelscript.maxCompletionItems` | `500` | Maximum completion items returned, from 1 to 2000. |

Each setting also accepts the existing `coppercubeAngelScript.*` name. For each setting, explicit workspace values take precedence over explicit user values; at the same scope, `angelscript.*` wins over `coppercubeAngelScript.*`. Explicit empty arrays and `false` count as configured values. Defaults apply only when neither name is explicitly configured. The extension reads workspace-wide settings without a folder scope and uses the first workspace folder as its root.

The API and module picker commands edit the effective values and save at workspace scope. They update an existing legacy workspace setting when no neutral workspace setting exists; otherwise they write the neutral setting. Existing command identifiers and the worker's configuration protocol remain unchanged.

Open the `AngelScript: Open Settings` command to see all extension settings together. Boolean and numeric controls use VS Code's standard settings editors; API paths and module graphs can be managed with their dedicated picker commands. Open documents are sent as unsaved overlays to the worker. AngelScript performs preprocessing, compilation, native registration and reflection; the LSP layer maps those results to editor requests, including semantic tokens for reflected script/native classes and interfaces. Native interface declarations must remain `interface` declarations in the API file so the compiler and reflection model agree. Completion filters reflected/source symbols by the current word and receiver, includes substring matches, and ranks prefix and simple return-type matches first. Hover and go-to-definition use reflected signatures and source locations when available. For incomplete edits, hover and member completion may reuse last-successful function-local inference only if the function header and complete local declaration statement are unchanged; it does not apply to inlay hints. Lexical extraction remains a conservative fallback, and these features are best-effort rather than full semantic analysis.

When a configured module fails to compile, its reflection is discarded by AngelScript and dependent modules are skipped for that analysis to avoid cascaded errors. Independent modules and native declarations remain available, and the lexical index can still provide source-based editor results for the failed module.

### Type inlay hints

The worker provides LSP inlay hints for compiler-reflected local `auto` declarations in free functions, class methods, constructors, and destructors, such as `auto count = 42;` displaying `: int`. These are based on AngelScript compilation and reflection, not expression evaluation or textual guesses. Hints are withheld until current analysis is available and when the reflected variable type is ambiguous; explicit declarations and globals are not currently hinted. Control visibility with VS Code's `editor.inlayHints.enabled` setting.

If hints are missing, first check that `editor.inlayHints.enabled` is not set to `off` and that the document compiled without errors. Packaging chooses the newest worker by modification time across Debug/Release build outputs and the worker already staged in the extension bundle. A CMake build that copies a fresh worker into `angelscript-vscode/bin/windows-x64` therefore remains authoritative during prepublish instead of being replaced by an older configuration; set `ANGELSCRIPT_LSP_WORKER` to an explicit executable path when necessary. `node --test angelscript-vscode/extension.test.js` checks inlay responses from the selected worker when one is available, not only whether the executable starts.

### Inferred local hover and completion

Hover on an `auto` local shows its compiler-deduced type. Member completion resolves inferred object and template-array receivers, including indexed array elements. When a temporary syntax error occurs during editing, the worker may reuse a previous successful local type only if that local’s complete declaration statement and enclosing function header are unchanged; changing its initializer prevents stale suggestions. This recovery applies to hover and completion, not inlay hints, and requires current analysis (`analyzeOnChange` must not be disabled).

## Semantic highlighting and colors

When semantic highlighting is enabled and the worker provides semantic tokens, script symbols use standard token types and familiar C#-like TextMate fallback scopes. Application-registered API types, functions, methods, variables and properties can additionally carry the `nativeApi` modifier. Their fallback scopes use the theme's `support.*` colors instead; namespaces have no native-specific styling. Colors depend on the active theme and may be the same for script and native symbols.

VS Code uses these TextMate scopes only when a semantic theme rule does not match the token. A theme's general rule such as `class` or `function` can therefore override the native fallback even without mentioning `nativeApi`. Semantic highlighting is enabled by default for AngelScript and can be overridden with `editor.semanticHighlighting.enabled`; when disabled or unavailable, the TextMate grammar still provides syntax highlighting but cannot distinguish native symbols. A worker that emits the `nativeApi` modifier is required for the native distinction.

To customize semantic colors or styles explicitly, add rules such as these to VS Code settings; use theme-specific settings or colors appropriate for your theme if needed:

```json
{
  "editor.semanticTokenColorCustomizations": {
    "enabled": true,
    "rules": {
      "class.nativeApi:angelscript": { "italic": true },
      "function.nativeApi:angelscript": { "italic": true },
      "method.nativeApi:angelscript": { "italic": true },
      "property.nativeApi:angelscript": { "italic": true }
    }
  }
}
```

Other applicable selectors include `type`, `interface`, `struct`, `enum`, `enumMember`, and `variable` with `.nativeApi:angelscript`. Use `Developer: Inspect Editor Tokens and Scopes` to inspect the token, its modifiers, and the matching theme rule. TextMate fallback scopes can also be customized via `editor.tokenColorCustomizations`, but semantic theme rules take precedence.

## Tests

The VS Code tests and C++ protocol tests travel with the tooling tree. From its root, build and run them with:

```powershell
cmake --build cmake-build-debug --target AngelscriptLspWorker AngelscriptLspTests --config Debug
ctest --test-dir cmake-build-debug -C Debug -R AngelscriptLspTests --output-on-failure
node --test angelscript-vscode/extension.test.js
```

The native test exercises JSON-RPC initialization, completion, diagnostics, and diagnostic
clearing. The VS Code test also starts the built worker over stdio.
