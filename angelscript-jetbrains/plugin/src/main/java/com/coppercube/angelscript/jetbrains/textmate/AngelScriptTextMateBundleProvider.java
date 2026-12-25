package com.coppercube.angelscript.jetbrains.textmate;

import com.intellij.openapi.diagnostic.Logger;
import org.jetbrains.plugins.textmate.api.TextMateBundleProvider;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

public final class AngelScriptTextMateBundleProvider implements TextMateBundleProvider {
    private static final Logger LOG = Logger.getInstance(AngelScriptTextMateBundleProvider.class);
    private static volatile Path bundleDirectory;

    @Override
    public List<PluginBundle> getBundles() {
        try {
            return List.of(new PluginBundle("AngelScript", bundleDirectory()));
        } catch (IOException exception) {
            LOG.error("Could not unpack the bundled AngelScript TextMate grammar.", exception);
            return List.of();
        }
    }

    private static Path bundleDirectory() throws IOException {
        Path current = bundleDirectory;
        if (current != null && Files.isDirectory(current)) {
            return current;
        }
        synchronized (AngelScriptTextMateBundleProvider.class) {
            current = bundleDirectory;
            if (current == null || !Files.isDirectory(current)) {
                current = Files.createTempDirectory("coppercube-angelscript-textmate-");
                copyResource("/textmate/package.json", current.resolve("package.json"));
                copyResource("/textmate/language-configuration.json", current.resolve("language-configuration.json"));
                Path syntax = Files.createDirectories(current.resolve("syntaxes"));
                copyResource("/textmate/syntaxes/angelscript.tmLanguage.json", syntax.resolve("angelscript.tmLanguage.json"));
                bundleDirectory = current;
            }
        }
        return current;
    }

    private static void copyResource(String name, Path destination) throws IOException {
        try (InputStream input = AngelScriptTextMateBundleProvider.class.getResourceAsStream(name)) {
            if (input == null) {
                throw new IOException("Bundled TextMate resource is missing: " + name);
            }
            Files.copy(input, destination);
        }
    }
}