package com.coppercube.angelscript.jetbrains.lsp;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;

final class BundledWorker {
    private static volatile Path executable;

    private BundledWorker() {
    }

    static Path executable() throws IOException {
        Path current = executable;
        if (current != null && Files.isRegularFile(current)) {
            return current;
        }
        synchronized (BundledWorker.class) {
            current = executable;
            if (current == null || !Files.isRegularFile(current)) {
                try (InputStream input = BundledWorker.class.getResourceAsStream("/bin/windows-x64/AngelscriptLspWorker.exe")) {
                    if (input == null) {
                        throw new IOException("Bundled Windows x64 worker is missing from this plugin.");
                    }
                    Path directory = Files.createTempDirectory("coppercube-angelscript-lsp-");
                    current = directory.resolve("AngelscriptLspWorker.exe");
                    Files.copy(input, current);
                    executable = current;
                }
            }
        }
        return current;
    }

    static Path apiFile() throws IOException {
        Path directory = executable().getParent();
        Path api = directory.resolve("as.predefined");
        if (!Files.isRegularFile(api)) {
            try (InputStream input = BundledWorker.class.getResourceAsStream("/api/as.predefined")) {
                if (input == null) throw new IOException("Bundled as.predefined is missing from this plugin.");
                Files.copy(input, api);
            }
        }
        return api;
    }
}