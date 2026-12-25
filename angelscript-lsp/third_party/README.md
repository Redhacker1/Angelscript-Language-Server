# Vendored dependencies

These sources are kept in the tooling tree so the language server can be configured, built,
and tested without a CopperCube checkout. No build step reads from the game repository.

## AngelScript

The vendored SDK is AngelScript 2.39.0, from the AngelCode Scripting Library at
<https://www.angelcode.com/angelscript/>. It was copied from the customized SDK used by
CopperCube. Preserve the license and attribution notice included in the AngelScript source
files; a copy of that notice is in `angelscript/LICENSE.txt`.

## ScriptBuilder

`ScriptBuilder/` contains the `CScriptBuilder` add-on source copied from CopperCube's
AngelScript integration. It is an AngelScript SDK add-on and is distributed under the
AngelScript license above. Its include and implementation files are retained here because
the worker uses the script builder during standalone analysis.

## ScriptHelper configuration loader

`scripthelper_config.cpp` contains AngelScript 2.39.0's public `ConfigEngineFromStream`
helper from the `scripthelper` add-on, isolated from unrelated helper features and their
autowrapper dependency. It reads configuration streams produced by the matching
`WriteConfigToStream` helper and is distributed under the AngelScript license above. The
worker uses it only to configure a compile-only analysis engine; it does not execute the
registered placeholder callbacks.

## jsonxx

`jsonxx/` contains jsonxx 0.22-alpha by Hong Jiang and contributors, copied from the
CopperCube dependency checkout. The upstream project is <https://github.com/hjiang/jsonxx>;
its MIT license is included in `jsonxx/LICENSE`.