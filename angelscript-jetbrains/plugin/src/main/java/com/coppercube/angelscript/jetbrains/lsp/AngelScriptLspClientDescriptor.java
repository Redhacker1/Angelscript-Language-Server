package com.coppercube.angelscript.jetbrains.lsp;

import com.intellij.execution.configurations.GeneralCommandLine;
import com.intellij.openapi.project.Project;
import com.intellij.openapi.vfs.VirtualFile;
import com.intellij.platform.lsp.api.ProjectWideLspClientDescriptor;
import com.google.gson.JsonArray;
import com.google.gson.JsonObject;
import com.google.gson.JsonElement;
import org.jetbrains.annotations.NotNull;
import org.jetbrains.annotations.Nullable;

import java.io.IOException;

public final class AngelScriptLspClientDescriptor extends ProjectWideLspClientDescriptor {
    public AngelScriptLspClientDescriptor(@NotNull Project project) {
        super(project, "CopperCube AngelScript");
    }

    @Override
    public boolean isSupportedFile(@NotNull VirtualFile file) {
        final String extension = file.getExtension();
        return "as".equalsIgnoreCase(extension) || "asc".equalsIgnoreCase(extension);
    }

    @Override
    public @NotNull GeneralCommandLine createCommandLine() {
        try {
            return new GeneralCommandLine(BundledWorker.executable().toString(), "--stdio");
        } catch (IOException exception) {
            throw new IllegalStateException("Could not prepare the bundled AngelScript LSP worker.", exception);
        }
    }

    @Override
    public @Nullable JsonElement getInitializationOptions() {
            JsonArray apiDirectories = new JsonArray();
            try { apiDirectories.add(BundledWorker.apiFile().toString()); }
            catch (IOException ignored) { }
            JsonObject options = new JsonObject();
            options.add("defaultApiDirectories", apiDirectories);
            return options;
    }
}