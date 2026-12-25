plugins {
    java
    id("org.jetbrains.intellij.platform") version "2.20.1"
}

group = "com.coppercube.angelscript"
version = providers.gradleProperty("pluginVersion").get()

repositories {
    mavenCentral()
    intellijPlatform { defaultRepositories() }
}

dependencies {
    intellijPlatform {
        intellijIdeaUltimate(providers.gradleProperty("platformVersion"))
        bundledPlugin("org.jetbrains.plugins.textmate")
        pluginVerifier()
        zipSigner()
    }
}

java {
    toolchain {
        languageVersion.set(JavaLanguageVersion.of(21))
    }
}

val toolingRoot = layout.projectDirectory.dir("../..").asFile.canonicalFile
val generatedAssets = layout.buildDirectory.dir("generated/angelscript-plugin-assets")
val workerSource = providers.gradleProperty("angelscriptWorker")
    .map(::file)
    .orElse(providers.provider {
        toolingRoot.resolve("cmake-build-debug/tools/angelscript-lsp/AngelscriptLspWorker.exe")
    })

val prepareBundledAssets by tasks.registering(Copy::class) {
    from(workerSource) {
        into("bin/windows-x64")
        rename { "AngelscriptLspWorker.exe" }
    }
    from(toolingRoot.resolve("angelscript-vscode/syntaxes/angelscript.tmLanguage.json")) {
        into("textmate/syntaxes")
    }
    from(toolingRoot.resolve("angelscript-vscode/language-configuration.json")) {
        into("textmate")
    }
    from(toolingRoot.resolve("angelscript-jetbrains/plugin/src/main/textmate/package.json")) {
        into("textmate")
    }
    doLast {
        val defaults = providers.gradleProperty("angelscriptDefaultApiDirectories")
            .orNull
            ?.split(';')
            ?.map(String::trim)
            ?.filter(String::isNotEmpty)
            ?: emptyList()
        val config = generatedAssets.get().asFile.resolve("default-config.properties")
        config.parentFile.mkdirs()
        config.writeText(defaults.mapIndexed { index, value -> "apiDirectory.$index=$value" }.joinToString("\n") + "\n")
    }
    into(generatedAssets)
    doFirst {
        check(workerSource.get().isFile) {
            "Native worker not found at ${workerSource.get()}; build the AngelscriptLspWorker CMake target or set -PangelscriptWorker=..."
        }
    }
}

sourceSets.main {
    resources.srcDir(generatedAssets)
}

tasks.processResources {
    dependsOn(prepareBundledAssets)
}

intellijPlatform {
    pluginConfiguration {
        version = project.version.toString()
        ideaVersion {
            sinceBuild = "262"
        }
    }
}