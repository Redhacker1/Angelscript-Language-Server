package com.coppercube.angelscript.jetbrains.lsp;

import com.intellij.openapi.project.Project;
import com.intellij.openapi.vfs.VirtualFile;
import com.intellij.platform.lsp.api.LspIntegrationProvider;
import com.intellij.platform.lsp.api.LspIntegrationProvider.LspClientStarter;
import org.jetbrains.annotations.NotNull;

public final class AngelScriptLspIntegrationProvider implements LspIntegrationProvider {
    @Override
    public void fileOpened(@NotNull Project project, @NotNull VirtualFile file, @NotNull LspClientStarter clientStarter) {
        if (isAngelScriptFile(file)) {
            clientStarter.ensureClientStarted(new AngelScriptLspClientDescriptor(project));
        }
    }

    private static boolean isAngelScriptFile(VirtualFile file) {
        return "as".equalsIgnoreCase(file.getExtension()) || "asc".equalsIgnoreCase(file.getExtension());
    }
}