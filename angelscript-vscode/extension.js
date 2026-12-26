const path = require('node:path');
const fs = require('node:fs');
const vscode = require('vscode');
const { LanguageClient, ErrorAction, CloseAction } = require('vscode-languageclient/node');

let client;
let outputChannel;

async function activate(context) {
  const configuration = section => vscode.workspace.getConfiguration(section);
  const setting = (name, fallback) => {
    const neutral = configuration('angelscript');
    const legacy = configuration('coppercubeAngelScript');
    const neutralValues = neutral.inspect(name);
    const legacyValues = legacy.inspect(name);
    for (const scope of ['workspaceValue', 'globalValue']) {
      if (neutralValues?.[scope] !== undefined) return neutralValues[scope];
      if (legacyValues?.[scope] !== undefined) return legacyValues[scope];
    }
    return neutral.get(name, fallback);
  };
  const workspaceTarget = name => {
    const neutral = configuration('angelscript');
    const legacy = configuration('coppercubeAngelScript');
    return neutral.inspect(name)?.workspaceValue === undefined && legacy.inspect(name)?.workspaceValue !== undefined
      ? legacy : neutral;
  };
  const workspaceRoot = () => vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
  const workspaceRelative = filePath => {
    const root = workspaceRoot();
    if (!root) return filePath;
    const relative = path.relative(root, filePath);
    const outsideWorkspace = relative === '..' || relative.startsWith(`..${path.sep}`) || path.isAbsolute(relative);
    return outsideWorkspace ? filePath : (relative || '.').replaceAll(path.sep, '/');
  };
  const configureApiDirectories = async () => {
    const target = workspaceTarget('apiDirectories');
    const draft = [...setting('apiDirectories', [])];
    while (true) {
      const choice = await vscode.window.showQuickPick([
        { label: 'Add API files or folders', value: 'add' },
        ...draft.map((directory, index) => ({
          label: `Remove ${directory}`,
          description: 'Remove this API path from the workspace',
          value: 'remove',
          index
        })),
        { label: 'Clear all API paths', value: 'clear' },
        { label: 'Save API directories', value: 'save' },
        { label: 'Cancel without saving', value: 'cancel' }
      ], { title: 'Manage Native API Directories' });
      if (!choice || choice.value === 'cancel') return;
      if (choice.value === 'save') {
        await target.update('apiDirectories', draft, vscode.ConfigurationTarget.Workspace);
        return;
      }
      if (choice.value === 'clear') {
        draft.length = 0;
        continue;
      }
      if (choice.value === 'remove') {
        draft.splice(choice.index, 1);
        continue;
      }
      if (choice.value === 'add') {
        const selected = await vscode.window.showOpenDialog({
          canSelectFiles: true,
          canSelectFolders: true,
          canSelectMany: true,
          openLabel: 'Add AngelScript API declarations',
          filters: { 'AngelScript API': ['predefined', 'asapi', 'as', 'asc'] }
        });
        if (!selected) continue;
        for (const item of selected) {
          const directory = workspaceRelative(item.fsPath);
          if (!draft.includes(directory)) draft.push(directory);
        }
      }
    }
  };
  const modulePaths = module => Array.isArray(module?.paths)
    ? module.paths
    : (module?.path ? [module.path] : []);
  const chooseModuleFolders = async () => {
    const selected = await vscode.window.showOpenDialog({
      canSelectFolders: true,
      canSelectMany: true,
      openLabel: 'Use folders for this AngelScript module'
    });
    if (!selected?.length) return undefined;
    return [...new Set(selected.map(item => workspaceRelative(item.fsPath)))];
  };
  const collectModule = async (existing, modules) => {
    const name = await vscode.window.showInputBox({
      title: existing ? 'Edit AngelScript Module' : 'Add AngelScript Module',
      prompt: 'Enter a unique module name.',
      value: existing?.name || ''
    });
    if (name === undefined) return undefined;
    const normalizedName = name.trim();
    if (!normalizedName) {
      vscode.window.showWarningMessage('An AngelScript module name is required.');
      return undefined;
    }
    if (modules.some(module => module !== existing &&
        module.name?.toLocaleLowerCase() === normalizedName.toLocaleLowerCase())) {
      vscode.window.showWarningMessage(`A module named '${normalizedName}' already exists.`);
      return undefined;
    }

    let folders;
    const currentFolders = modulePaths(existing);
    if (existing && currentFolders.length) {
      const folderChoice = await vscode.window.showQuickPick([
        { label: 'Keep existing folders', value: 'keep' },
        { label: 'Choose replacement folders', value: 'choose' }
      ], { title: `Folders for ${normalizedName}` });
      if (!folderChoice) return undefined;
      folders = folderChoice.value === 'keep' ? currentFolders : await chooseModuleFolders();
    } else {
      folders = await chooseModuleFolders();
    }
    if (!folders?.length) return undefined;

    const currentDependencies = Array.isArray(existing?.dependsOn) ? existing.dependsOn : [];
    const availableModules = modules.filter(module => module !== existing && module.name);
    const availableNames = new Set(availableModules.map(module => module.name));
    const dependencyNames = [...new Set([
      ...availableModules.map(module => module.name),
      ...currentDependencies
    ])];
    const dependencies = await vscode.window.showQuickPick(dependencyNames.map(dependency => ({
      label: dependency,
      description: availableNames.has(dependency) ? undefined : 'Dependency is not currently configured',
      name: dependency,
      picked: currentDependencies.includes(dependency)
    })), {
      title: `Dependencies for ${normalizedName}`,
      placeHolder: 'Select modules that must compile first; leave empty for none.',
      canPickMany: true
    });
    if (dependencies === undefined) return undefined;

    const result = { ...(existing || {}), name: normalizedName };
    delete result.path;
    delete result.paths;
    delete result.dependsOn;
    if (folders.length === 1) result.path = folders[0];
    else result.paths = folders;
    const dependsOn = dependencies.map(dependency => dependency.name || dependency.label);
    if (dependsOn.length) result.dependsOn = dependsOn;
    return result;
  };
  const configureModules = async () => {
    const target = workspaceTarget('modules');
    const draft = setting('modules', []).map(module => ({
      ...module,
      ...(Array.isArray(module.paths) ? { paths: [...module.paths] } : {}),
      ...(Array.isArray(module.dependsOn) ? { dependsOn: [...module.dependsOn] } : {})
    }));
    while (true) {
      const choice = await vscode.window.showQuickPick([
        { label: 'Add a module', value: 'add' },
        ...draft.flatMap((module, index) => [
          {
            label: `Edit ${module.name}`,
            description: [...modulePaths(module), ...(module.dependsOn || []).map(name => `depends on ${name}`)].join(', '),
            value: 'edit',
            index
          },
          { label: `Remove ${module.name}`, value: 'remove', index }
        ]),
        { label: 'Reset to automatic discovery', value: 'reset' },
        { label: 'Save module configuration', value: 'save' },
        { label: 'Cancel without saving', value: 'cancel' }
      ], { title: 'Manage AngelScript Modules' });
      if (!choice || choice.value === 'cancel') return;
      if (choice.value === 'save') {
        await target.update('modules', draft, vscode.ConfigurationTarget.Workspace);
        return;
      }
      if (choice.value === 'add') {
        const module = await collectModule(undefined, draft);
        if (!module) return;
        draft.push(module);
        continue;
      }
      if (choice.value === 'edit') {
        const module = await collectModule(draft[choice.index], draft);
        if (!module) return;
        draft[choice.index] = module;
        continue;
      }
      if (choice.value === 'remove') {
        const removed = draft[choice.index];
        const dependents = draft.filter((module, index) => index !== choice.index &&
          Array.isArray(module.dependsOn) && module.dependsOn.includes(removed.name));
        if (dependents.length) {
          const confirmation = await vscode.window.showWarningMessage(
            `Removing '${removed.name}' also removes it from the dependencies of ${dependents.map(module => module.name).join(', ')}.`,
            'Remove module and references');
          if (confirmation !== 'Remove module and references') continue;
        }
        draft.splice(choice.index, 1);
        for (let index = 0; index < draft.length; ++index) {
          const module = draft[index];
          if (!Array.isArray(module.dependsOn) || !module.dependsOn.includes(removed.name)) continue;
          const dependsOn = module.dependsOn.filter(name => name !== removed.name);
          const updated = { ...module };
          if (dependsOn.length) updated.dependsOn = dependsOn;
          else delete updated.dependsOn;
          draft[index] = updated;
        }
        continue;
      }
      if (choice.value === 'reset') {
        const confirmation = await vscode.window.showWarningMessage(
          'Resetting modules uses the workspace manifest or automatic workspace discovery.',
          'Reset module list');
        if (confirmation === 'Reset module list') draft.length = 0;
      }
    }
  };
  const configureWorkspace = async () => {
    if (!workspaceRoot()) {
      vscode.window.showWarningMessage('Open an AngelScript workspace before configuring it.');
      return;
    }
    const choice = await vscode.window.showQuickPick([
      { label: 'Manage native API directories', value: 'api' },
      { label: 'Manage script modules', value: 'modules' },
      { label: 'Open all AngelScript settings', value: 'settings' }
    ], { title: 'AngelScript Workspace Configuration' });
    if (!choice) return;
    if (choice.value === 'settings') {
      await vscode.commands.executeCommand('workbench.action.openSettings', '@ext:coppercube-custom.coppercube-angelscript');
      return;
    }
    if (choice.value === 'api') await configureApiDirectories();
    if (choice.value === 'modules') await configureModules();
  };
  if (vscode.commands?.registerCommand) {
    context.subscriptions.push(
      vscode.commands.registerCommand('coppercubeAngelScript.configureWorkspace', configureWorkspace),
      vscode.commands.registerCommand('coppercubeAngelScript.configureApiDirectories', configureApiDirectories),
      vscode.commands.registerCommand('coppercubeAngelScript.configureModules', configureModules),
      vscode.commands.registerCommand('coppercubeAngelScript.openSettings', () =>
        vscode.commands.executeCommand('workbench.action.openSettings', '@ext:coppercube-custom.coppercube-angelscript'))
    );
  }
  let packagedDefaults = [];
  try {
    packagedDefaults = require(path.join(context.extensionPath, 'default-config.json')).apiDirectories || [];
  } catch {
    // Development checkouts use the empty default until packaging supplies one.
  }
  const embeddedApi = path.join(context.extensionPath, 'api', 'as.predefined');
  const currentSettings = () => {
    const apiDirectories = setting('apiDirectories', []);
    return {
      apiDirectories,
      defaultApiDirectories: apiDirectories.length ? [] :
        (packagedDefaults.length ? packagedDefaults : (fs.existsSync(embeddedApi) ? [embeddedApi] : [])),
      modules: setting('modules', []),
      analyzeOnChange: setting('analyzeOnChange', true),
      enableDiagnostics: setting('enableDiagnostics', true),
      maxCompletionItems: setting('maxCompletionItems', 500)
    };
  };
  const initialSettings = currentSettings();
  const workerExecutable = path.join(context.extensionPath, 'bin', 'windows-x64', 'AngelscriptLspWorker.exe');

  const serverOptions = {
    run: { command: workerExecutable, args: ['--stdio'] },
    debug: { command: workerExecutable, args: ['--stdio'] }
  };
  const watcher = vscode.workspace.createFileSystemWatcher('**/*.{as,asc,asapi,predefined,asworkspace,asproject}');
  context.subscriptions.push(watcher);
  const clientOptions = {
    documentSelector: [{ scheme: 'file', language: 'angelscript' }],
    initializationOptions: { coppercubeAngelScript: initialSettings },
    synchronize: {
      fileEvents: watcher
    },
    traceOutputChannel: vscode.window?.createOutputChannel
      ? vscode.window.createOutputChannel('CopperCube AngelScript Trace')
      : undefined,
    errorHandler: {
      error: (error, message, count) => {
        console.error('CopperCube AngelScript LSP error', { error, message, count });
        return { action: ErrorAction.Continue };
      },
      closed: () => {
        console.error('CopperCube AngelScript LSP connection closed');
        return { action: CloseAction.Restart };
      }
    }
  };

  outputChannel = vscode.window.createOutputChannel('AngelScript');
  context.subscriptions.push(outputChannel);
  client = new LanguageClient('coppercubeAngelScript', 'CopperCube AngelScript', serverOptions, clientOptions);
  context.subscriptions.push(client);
  await client.start();
  let apiWatchers = [];
  const notifyApiChange = (uri, type) => {
    client.sendNotification('workspace/didChangeWatchedFiles', {
      changes: [{ uri: uri.toString(), type }]
    });
  };
  const refreshApiWatchers = settings => {
    for (const apiWatcher of apiWatchers)
      apiWatcher.dispose();
    apiWatchers = [];

    const root = workspaceRoot();
    const directories = [...(settings.apiDirectories || []), ...(settings.defaultApiDirectories || [])];
    const watched = new Set();
    for (const directory of directories)
    {
      const target = path.isAbsolute(directory)
        ? directory
        : path.resolve(root || process.cwd(), directory);
      let pattern = target;
      try
      {
        pattern = fs.statSync(target).isDirectory()
          ? path.join(target, '**', '*.{as,asc,asapi,predefined}')
          : target;
      }
      catch
      {
        pattern = path.join(target, '**', '*.{as,asc,asapi,predefined}');
      }
      pattern = pattern.replaceAll(path.sep, '/');
      if (watched.has(pattern))
        continue;
      watched.add(pattern);
      const apiWatcher = vscode.workspace.createFileSystemWatcher(pattern);
      for (const [event, type] of [['onDidCreate', 1], ['onDidChange', 2], ['onDidDelete', 3]])
      {
        if (typeof apiWatcher[event] === 'function')
          apiWatcher[event](uri => notifyApiChange(uri, type));
      }
      apiWatchers.push(apiWatcher);
    }
  };
  refreshApiWatchers(initialSettings);
  if (typeof client.onNotification === 'function') {
    client.onNotification('window/logMessage', params => {
      if (params?.message) outputChannel.appendLine(params.message);
    });
  }
  context.subscriptions.push(vscode.workspace.onDidChangeConfiguration(event => {
    if (event.affectsConfiguration('coppercubeAngelScript') || event.affectsConfiguration('angelscript')) {
      const settings = currentSettings();
      refreshApiWatchers(settings);
      client.sendNotification('workspace/didChangeConfiguration', {
        settings: { coppercubeAngelScript: settings }
      });
    }
  }));
}

function deactivate() {
  return client?.stop();
}

module.exports = { activate, deactivate };
