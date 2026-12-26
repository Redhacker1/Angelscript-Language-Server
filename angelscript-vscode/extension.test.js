const assert = require('node:assert/strict');
const fs = require('node:fs');
const Module = require('node:module');
const os = require('node:os');
const path = require('node:path');
const { pathToFileURL } = require('node:url');
const { spawn } = require('node:child_process');
const test = require('node:test');
const { copyWorker, findBuiltWorker, getWorkerCandidates, resolveWorkerSource } = require('./scripts/copy-worker');

function withTemporaryDirectory(callback) {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'coppercube-lsp-worker-test-'));
  try {
    callback(directory);
  } finally {
    fs.rmSync(directory, { recursive: true, force: true });
  }
}

function createWorkerFile(filePath, contents = 'test worker') {
  fs.mkdirSync(path.dirname(filePath), { recursive: true });
  fs.writeFileSync(filePath, contents);
}

test('package exposes graphical workspace configuration commands and settings', () => {
  const manifest = JSON.parse(fs.readFileSync(path.join(__dirname, 'package.json'), 'utf8'));
  const commands = manifest.contributes.commands.map(command => command.command);
  assert.deepEqual(commands, [
    'coppercubeAngelScript.configureWorkspace',
    'coppercubeAngelScript.configureApiDirectories',
    'coppercubeAngelScript.configureModules',
    'coppercubeAngelScript.openSettings'
  ]);
  const properties = manifest.contributes.configuration.properties;
  assert.ok(properties['coppercubeAngelScript.apiDirectories'].markdownDescription.includes('configureApiDirectories'));
  assert.ok(properties['coppercubeAngelScript.modules'].markdownDescription.includes('configureModules'));
  assert.ok(manifest.contributes.configuration.properties['coppercubeAngelScript.analyzeOnChange']);
  assert.ok(manifest.contributes.configuration.properties['coppercubeAngelScript.enableDiagnostics']);
  assert.ok(manifest.contributes.configuration.properties['coppercubeAngelScript.maxCompletionItems']);
  assert.deepEqual([
    properties['coppercubeAngelScript.apiDirectories'].order,
    properties['coppercubeAngelScript.modules'].order,
    properties['coppercubeAngelScript.analyzeOnChange'].order,
    properties['coppercubeAngelScript.enableDiagnostics'].order,
    properties['coppercubeAngelScript.maxCompletionItems'].order
  ], [1, 2, 3, 4, 5]);
  for (const name of ['apiDirectories', 'modules', 'analyzeOnChange', 'enableDiagnostics', 'maxCompletionItems']) {
    const neutral = properties[`angelscript.${name}`];
    const legacy = properties[`coppercubeAngelScript.${name}`];
    assert.ok(neutral, `missing neutral setting ${name}`);
    for (const key of ['type', 'items', 'default', 'minimum', 'maximum']) {
      assert.deepEqual(neutral[key], legacy[key], `${name} ${key}`);
    }
  }
});

test('sample workspace settings preserve a configured module dependency graph', () => {
  const settings = JSON.parse(fs.readFileSync(path.join(__dirname, 'test', 'fixtures', 'workspace-settings.json'), 'utf8'));
  assert.deepEqual(settings['coppercubeAngelScript.apiDirectories'], ['api']);
  assert.deepEqual(settings['coppercubeAngelScript.modules'], [
    { name: 'base', path: 'base' },
    { name: 'app', paths: ['shared', 'app'], dependsOn: ['base'] }
  ]);
});

test('TextMate grammar recognizes using as a keyword without matching identifiers', () => {
  const grammar = JSON.parse(fs.readFileSync(path.join(__dirname, 'syntaxes', 'angelscript.tmLanguage.json'), 'utf8'));
  const keywords = grammar.repository.keywords.patterns;
  const usingRule = keywords.find(rule => new RegExp(rule.match).test('using'));
  assert.ok(usingRule, 'using must have a keyword scope');
  assert.match(usingRule.name, /^keyword\./);
  const expression = new RegExp(usingRule.match, 'g');
  assert.deepEqual([...('using namespace Engine::Physics; usingValue; reusing;').matchAll(expression)].map(match => match[0]), ['using']);
});

test('TextMate grammar recognizes this as a keyword without matching identifiers', () => {
  const grammar = JSON.parse(fs.readFileSync(path.join(__dirname, 'syntaxes', 'angelscript.tmLanguage.json'), 'utf8'));
  const keyword = grammar.repository.keywords.patterns.find(rule => new RegExp(rule.match).test('this'));
  assert.ok(keyword, 'this must have a keyword scope');
  assert.match(keyword.name, /^keyword\./);
  const expression = new RegExp(keyword.match, 'g');
  assert.deepEqual([...('this thisValue').matchAll(expression)].map(match => match[0]), ['this']);
});

test('TextMate grammar scopes every qualified namespace-import segment as a namespace', () => {
  const grammar = JSON.parse(fs.readFileSync(path.join(__dirname, 'syntaxes', 'angelscript.tmLanguage.json'), 'utf8'));
  const imports = grammar.repository.namespaceImports;
  assert.ok(imports, 'namespace imports need a dedicated grammar context');
  assert.match(imports.end, /;/);
  assert.match(imports.end, /\$/);

  const declaration = 'using namespace irrlicht::Nodes;';
  const begin = new RegExp(imports.begin).exec(declaration);
  assert.ok(begin);
  assert.deepEqual(begin.slice(1), ['using', 'namespace']);
  const nameRule = imports.patterns.find(pattern => pattern.name === 'entity.name.namespace.angelscript');
  assert.ok(nameRule, 'qualified import names must not fall through to variable matching');
  assert.deepEqual([...declaration.matchAll(new RegExp(nameRule.match, 'g'))].map(match => match[0]), ['irrlicht', 'Nodes']);
  assert.equal(new RegExp(imports.begin).test('usingValue namespace Engine::Physics;'), false);
});

test('TextMate grammar scopes types, function names, and variables in AngelScript snippets', () => {
  const grammar = JSON.parse(fs.readFileSync(path.join(__dirname, 'syntaxes', 'angelscript.tmLanguage.json'), 'utf8'));
  const packageJson = JSON.parse(fs.readFileSync(path.join(__dirname, 'package.json'), 'utf8'));
  assert.ok(packageJson.contributes.grammars.some(grammarContribution =>
    grammarContribution.language === 'angelscript' && grammarContribution.scopeName === grammar.scopeName));

  const typePattern = new RegExp(grammar.repository.types.patterns[0].match);
  assert.equal('ScriptAnimator@ animator'.match(typePattern)?.[0], 'ScriptAnimator');
  assert.equal('ScriptAnimator@ createAnimator(AnimatorKind kind)'.match(typePattern)?.[0], 'ScriptAnimator');

  const declarationPattern = new RegExp(grammar.repository.typeDeclarations.patterns[0].match);
  assert.deepEqual('class ScriptAnimator'.match(declarationPattern)?.slice(1), ['class', 'ScriptAnimator']);

  const functionPattern = new RegExp(grammar.repository.functions.patterns[0].match);
  assert.equal('createAnimator(AnimatorKind kind)'.match(functionPattern)?.[0], 'createAnimator');

  const variablePattern = new RegExp(grammar.repository.variables.patterns[0].match);
  assert.equal('int count = 42;'.match(variablePattern)?.[0], 'count');
  assert.equal('AnimatorKind kind)'.match(variablePattern)?.[0], 'kind');
});

test('semantic scope contributions distinguish native API symbols without styling namespaces as native', () => {
  const manifest = JSON.parse(fs.readFileSync(path.join(__dirname, 'package.json'), 'utf8'));
  assert.equal(manifest.contributes.configurationDefaults['[angelscript]']['editor.semanticHighlighting.enabled'], true);
  assert.ok(manifest.contributes.semanticTokenModifiers?.some(modifier => modifier.id === 'nativeApi' && modifier.description));
  const contributions = manifest.contributes.semanticTokenScopes?.filter(entry => entry.language === 'angelscript');
  assert.equal(contributions?.length, 1, 'scopes must be specific to AngelScript');
  const scopes = contributions[0].scopes;
  const normal = {
    namespace: 'entity.name.namespace', type: 'entity.name.type', class: 'entity.name.type.class',
    interface: 'entity.name.type.interface', struct: 'entity.name.type.struct', enum: 'entity.name.type.enum',
    enumMember: 'variable.other.enummember', function: 'entity.name.function', method: 'entity.name.function.member',
    variable: 'variable.other.readwrite', property: 'variable.other.property', parameter: 'variable.parameter'
  };
  const native = {
    type: 'support.type.nativeApi.angelscript', class: 'support.class.nativeApi.angelscript',
    interface: 'support.type.interface.nativeApi.angelscript', struct: 'support.type.struct.nativeApi.angelscript',
    enum: 'support.type.enum.nativeApi.angelscript', enumMember: 'support.constant.nativeApi.angelscript',
    function: 'support.function.nativeApi.angelscript', method: 'support.function.member.nativeApi.angelscript',
    variable: 'support.variable.nativeApi.angelscript', property: 'support.variable.property.nativeApi.angelscript'
  };
  for (const [type, scope] of Object.entries(normal)) {
    assert.deepEqual(scopes[type], [scope], `normal ${type} scope`);
  }
  for (const [type, scope] of Object.entries(native)) {
    assert.deepEqual(scopes[`${type}.nativeApi`], [scope], `native ${type} scope`);
    assert.notDeepEqual(scopes[`${type}.nativeApi`], scopes[type]);
  }
  assert.ok(!Object.keys(scopes).some(selector => selector.includes('nativeApi') && (selector.startsWith('namespace') || selector.startsWith('*'))));
});

test('worker discovery accepts fallback build layouts and ignores x86 preset output', () => {
  withTemporaryDirectory(root => {
    const candidates = getWorkerCandidates(root);
    assert.equal(findBuiltWorker(root), null);
    for (const candidate of candidates.slice(2)) {
      createWorkerFile(candidate);
      assert.equal(findBuiltWorker(root), candidate);
      fs.rmSync(candidate);
    }

    const x86Worker = path.join(root, 'out', 'build', 'x86-debug', 'tools', 'angelscript-lsp', 'AngelscriptLspWorker.exe');
    createWorkerFile(x86Worker);
    assert.equal(findBuiltWorker(root), null);
  });
});

test('worker discovery supports an extracted tooling root without packaging a root API file', () => {
  withTemporaryDirectory(root => {
    const extensionDirectory = path.join(root, 'angelscript-vscode');
    fs.mkdirSync(extensionDirectory, { recursive: true });
    fs.writeFileSync(path.join(root, 'as.predefined'), 'project-specific native API');
    const candidates = getWorkerCandidates(root);
    const worker = candidates[0];
    createWorkerFile(worker, 'standalone worker');

    assert.equal(candidates.at(-1), path.join(
      extensionDirectory, 'bin', 'windows-x64', 'AngelscriptLspWorker.exe'
    ));
    assert.equal(findBuiltWorker(root), worker);
    const packagedWorker = copyWorker(
      resolveWorkerSource({}, root), path.join(root, 'bundle'), extensionDirectory, root
    );
    assert.equal(fs.readFileSync(packagedWorker, 'utf8'), 'standalone worker');
    assert.equal(fs.existsSync(path.join(extensionDirectory, 'api', 'as.predefined')), false);

    fs.rmSync(worker);
    createWorkerFile(candidates.at(-1), 'staged standalone worker');
    assert.equal(findBuiltWorker(root), candidates.at(-1));
  });
});

test('worker discovery selects the newest debug or release worker and packages that selection', () => {
  withTemporaryDirectory(root => {
    const candidates = getWorkerCandidates(root);
    const [debugWorker, releaseWorker, fallbackWorker] = candidates;
    createWorkerFile(debugWorker, 'debug build');
    createWorkerFile(releaseWorker, 'release build');
    createWorkerFile(fallbackWorker, 'fallback build');

    const older = new Date('2024-01-01T00:00:00Z');
    const newer = new Date('2024-01-02T00:00:00Z');
    fs.utimesSync(debugWorker, older, newer);
    fs.utimesSync(releaseWorker, older, older);
    assert.equal(findBuiltWorker(root), debugWorker);

    fs.utimesSync(debugWorker, older, older);
    fs.utimesSync(releaseWorker, older, newer);
    assert.equal(findBuiltWorker(root), releaseWorker);

    fs.utimesSync(debugWorker, older, newer);
    fs.utimesSync(releaseWorker, older, newer);
    assert.equal(findBuiltWorker(root), debugWorker);

    const destinationDirectory = path.join(root, 'bundle');
    const extensionDirectory = path.join(root, 'extension');
    const packagedWorker = copyWorker(
      resolveWorkerSource({}, root), destinationDirectory, extensionDirectory, root
    );
    assert.equal(fs.readFileSync(packagedWorker, 'utf8'), 'debug build');

    const override = path.join(root, 'custom', 'AngelScriptWorker.exe');
    createWorkerFile(override);
    assert.equal(resolveWorkerSource({ ANGELSCRIPT_LSP_WORKER: override }, root), override);

    const missingOverride = path.join(root, 'missing', 'AngelScriptWorker.exe');
    const source = resolveWorkerSource({ ANGELSCRIPT_LSP_WORKER: missingOverride }, root);
    assert.equal(source, missingOverride);
    assert.throws(
      () => copyWorker(source, path.join(root, 'bundle'), path.join(root, 'extension'), root),
      /ANGELSCRIPT_LSP_WORKER points to a missing worker executable/
    );
  });
});

test('worker discovery preserves a newer worker staged in the standalone extension bundle', () => {
  withTemporaryDirectory(root => {
    const [debugWorker, releaseWorker] = getWorkerCandidates(root);
    const bundledWorker = path.join(root, 'angelscript-vscode', 'bin', 'windows-x64', 'AngelscriptLspWorker.exe');
    createWorkerFile(debugWorker, 'debug build');
    createWorkerFile(releaseWorker, 'release build');
    createWorkerFile(bundledWorker, 'staged worker');

    const older = new Date('2024-01-01T00:00:00Z');
    const newer = new Date('2024-01-02T00:00:00Z');
    fs.utimesSync(debugWorker, older, older);
    fs.utimesSync(releaseWorker, older, older);
    fs.utimesSync(bundledWorker, older, newer);
    assert.equal(findBuiltWorker(root), bundledWorker);

    const extensionDirectory = path.join(root, 'angelscript-vscode');
    const packagedWorker = copyWorker(resolveWorkerSource({}, root), path.dirname(bundledWorker), extensionDirectory, root);
    assert.equal(packagedWorker, bundledWorker);
    assert.equal(fs.readFileSync(packagedWorker, 'utf8'), 'staged worker');
  });
});

test('worker discovery skips non-file preferred outputs before checking fallbacks', () => {
  withTemporaryDirectory(root => {
    const candidates = getWorkerCandidates(root);
    fs.mkdirSync(candidates[0], { recursive: true });
    fs.mkdirSync(candidates[1], { recursive: true });
    createWorkerFile(candidates[2]);
    assert.equal(findBuiltWorker(root), candidates[2]);
  });
});

test('missing worker error lists supported locations and recovery options', () => {
  withTemporaryDirectory(root => {
    assert.equal(findBuiltWorker(root), null);
    assert.throws(
      () => copyWorker(null, path.join(root, 'bundle'), path.join(root, 'extension'), root),
      error => error.message.includes('Build AngelscriptLspWorker or set ANGELSCRIPT_LSP_WORKER') &&
        error.message.includes(path.join(root, 'out', 'build', 'x64-release', 'tools', 'angelscript-lsp', 'AngelscriptLspWorker.exe'))
    );
  });
});

test('extension launches the bundled native worker over stdio and forwards workspace settings', async () => {
  let settings = { apiDirectories: [], modules: [] };
  let neutralSettings = {};
  let globalSettings = {};
  let neutralGlobalSettings = {};
  let onChange;
  let instance;
  const commands = new Map();
  const updates = [];
  const apiWatchers = [];
  const quickPickResponses = [];
  const openDialogResponses = [];
  const inputBoxResponses = [];
  const warningResponses = [];
  const watcher = { dispose() {} };
  const vscode = {
    workspace: {
      workspaceFolders: [{ uri: { fsPath: 'C:\\workspace' } }],
      createFileSystemWatcher: pattern => {
        if (pattern === '**/*.{as,asc,asapi,predefined,asworkspace,asproject}')
          return watcher;
        const apiWatcher = {
          pattern,
          disposed: false,
          dispose() { this.disposed = true; },
          onDidCreate() {},
          onDidChange() {},
          onDidDelete() {}
        };
        apiWatchers.push(apiWatcher);
        return apiWatcher;
      },
      onDidChangeConfiguration: callback => { onChange = callback; return { dispose() {} }; }
    },
    commands: {
      registerCommand: (name, handler) => { commands.set(name, handler); return { dispose() {} }; },
      executeCommand: async () => {}
    },
    window: {
      createOutputChannel: () => ({ dispose() {} }),
      showQuickPick: async items => {
        const response = quickPickResponses.shift();
        return typeof response === 'function' ? response(items) : response;
      },
      showOpenDialog: async () => openDialogResponses.shift(),
      showInputBox: async () => inputBoxResponses.shift(),
      showWarningMessage: async () => warningResponses.shift()
    },
    ConfigurationTarget: { Workspace: 'workspace' }
  };
  vscode.workspace.getConfiguration = section => ({
    get: (name, fallback) => (section === 'angelscript' ? neutralSettings[name] : settings[name]) ?? fallback,
    inspect: name => ({
      workspaceValue: (section === 'angelscript' ? neutralSettings : settings)[name],
      globalValue: (section === 'angelscript' ? neutralGlobalSettings : globalSettings)[name]
    }),
    update: async (name, value, target) => {
      updates.push({ name, value, target });
      (section === 'angelscript' ? neutralSettings : settings)[name] = value;
    }
  });
  class LanguageClient {
    constructor(id, name, serverOptions, clientOptions) {
      Object.assign(this, { id, name, serverOptions, clientOptions, notifications: [] });
      instance = this;
    }
    async start() {}
    async stop() {}
    sendNotification(method, params) { this.notifications.push({ method, params }); }
  }
  const originalLoad = Module._load;
  Module._load = function(request, ...args) {
    if (request === 'vscode') return vscode;
    if (request === 'vscode-languageclient/node') return { LanguageClient };
    return originalLoad.call(this, request, ...args);
  };
  let extension;
  try {
    extension = require('./extension');
  } finally {
    Module._load = originalLoad;
  }
  const context = { extensionPath: __dirname, subscriptions: [] };
  const originalExistsSync = fs.existsSync;
  const packagedWorker = path.join(__dirname, 'bin', 'windows-x64', 'AngelscriptLspWorker.exe');
  fs.existsSync = candidate => path.resolve(candidate) === path.resolve(packagedWorker);
  try {
    await extension.activate(context);
  } finally {
    fs.existsSync = originalExistsSync;
  }
  assert.equal(instance.serverOptions.run.command, packagedWorker);
  assert.deepEqual(instance.serverOptions.run.args, ['--stdio']);
  assert.equal(instance.serverOptions.debug.command, packagedWorker);
  assert.deepEqual(instance.serverOptions.debug.args, ['--stdio']);
  assert.deepEqual(instance.clientOptions.initializationOptions, {
    coppercubeAngelScript: {
      apiDirectories: [],
      defaultApiDirectories: [],
      modules: [],
      analyzeOnChange: true,
      enableDiagnostics: true,
      maxCompletionItems: 500
    }
  });
  assert.ok(context.subscriptions.includes(watcher));
  assert.ok(commands.has('coppercubeAngelScript.configureWorkspace'));
  assert.ok(commands.has('coppercubeAngelScript.configureApiDirectories'));
  assert.ok(commands.has('coppercubeAngelScript.configureModules'));
  assert.ok(commands.has('coppercubeAngelScript.openSettings'));

  quickPickResponses.push({ value: 'api' }, { value: 'add' }, { value: 'save' });
  openDialogResponses.push([{ fsPath: 'C:\\workspace\\api\\as.predefined' }]);
  await commands.get('coppercubeAngelScript.configureWorkspace')();
  assert.deepEqual(updates, [{
    name: 'apiDirectories',
    value: ['api/as.predefined'],
    target: 'workspace'
  }]);

  quickPickResponses.push({ value: 'remove', index: 0 }, { value: 'save' });
  await commands.get('coppercubeAngelScript.configureApiDirectories')();
  assert.deepEqual(updates[1], {
    name: 'apiDirectories',
    value: [],
    target: 'workspace'
  });
  const apiUpdateCount = updates.length;
  quickPickResponses.push({ value: 'add' }, undefined);
  openDialogResponses.push([{ fsPath: 'C:\\outside\\api.predefined' }]);
  await commands.get('coppercubeAngelScript.configureApiDirectories')();
  assert.equal(updates.length, apiUpdateCount, 'cancelling API path edits must discard the draft');

  quickPickResponses.push(
    { value: 'add' },
    [],
    { value: 'add' },
    [],
    { value: 'edit', index: 1 },
    { value: 'choose' },
    items => items.filter(item => item.name === 'ASRuntimeHelpers'),
    { value: 'save' }
  );
  inputBoxResponses.push('ASRuntimeHelpers', 'game', 'game');
  openDialogResponses.push(
    [{ fsPath: 'C:\\workspace\\scripting\\Engine' }],
    [
      { fsPath: 'C:\\workspace\\scripting\\shared' },
      { fsPath: 'C:\\workspace\\scripting\\game-old' }
    ],
    [
      { fsPath: 'C:\\workspace\\scripting\\shared' },
      { fsPath: 'C:\\workspace\\scripting\\game' }
    ]
  );
  await commands.get('coppercubeAngelScript.configureModules')();
  assert.deepEqual(updates[2], {
    name: 'modules',
    value: [
      { name: 'ASRuntimeHelpers', path: 'scripting/Engine' },
      { name: 'game', paths: ['scripting/shared', 'scripting/game'], dependsOn: ['ASRuntimeHelpers'] }
    ],
    target: 'workspace'
  });

  warningResponses.push(undefined);
  quickPickResponses.push({ value: 'remove', index: 0 }, { value: 'save' });
  await commands.get('coppercubeAngelScript.configureModules')();
  assert.deepEqual(updates[3], {
    name: 'modules',
    value: updates[2].value,
    target: 'workspace'
  }, 'cancelling removal confirmation should preserve the existing module graph');

  warningResponses.push('Remove module and references');
  quickPickResponses.push({ value: 'remove', index: 0 }, { value: 'save' });
  await commands.get('coppercubeAngelScript.configureModules')();
  assert.deepEqual(updates[4], {
    name: 'modules',
    value: [{ name: 'game', paths: ['scripting/shared', 'scripting/game'] }],
    target: 'workspace'
  }, 'removing a module should remove the confirmed dependency reference');

  const updateCount = updates.length;
  quickPickResponses.push({ value: 'add' }, [], undefined);
  inputBoxResponses.push('discarded');
  openDialogResponses.push([{ fsPath: 'C:\\workspace\\scripting\\discarded' }]);
  await commands.get('coppercubeAngelScript.configureModules')();
  assert.equal(updates.length, updateCount, 'cancelling the module editor must discard its draft');

  settings = {
    apiDirectories: ['api_native', 'plugins/api.predefined'],
    modules: [{ name: 'game', path: 'scripting/game' }],
    maxCompletionItems: 444
  };
  onChange({ affectsConfiguration: section => section === 'coppercubeAngelScript' });
  assert.equal(instance.notifications[0].method, 'workspace/didChangeConfiguration');
  assert.deepEqual(instance.notifications[0].params.settings.coppercubeAngelScript, {
    apiDirectories: ['api_native', 'plugins/api.predefined'],
    defaultApiDirectories: [],
    modules: [{ name: 'game', path: 'scripting/game' }],
    analyzeOnChange: true,
    enableDiagnostics: true,
    maxCompletionItems: 444
  });

  neutralGlobalSettings = { apiDirectories: ['global-neutral'], enableDiagnostics: false, maxCompletionItems: 123 };
  globalSettings = { analyzeOnChange: false, maxCompletionItems: 234 };
  neutralSettings = { modules: [], maxCompletionItems: 321 };
  const previousWatchers = apiWatchers.slice();
  onChange({ affectsConfiguration: section => section === 'angelscript' });
  assert.deepEqual(instance.notifications.at(-1).params.settings.coppercubeAngelScript, {
    apiDirectories: ['api_native', 'plugins/api.predefined'],
    defaultApiDirectories: [],
    modules: [],
    analyzeOnChange: false,
    enableDiagnostics: false,
    maxCompletionItems: 321
  });
  assert.ok(previousWatchers.every(item => item.disposed));
  assert.ok(apiWatchers.some(item => !item.disposed && item.pattern.includes('api_native')));

  settings = { apiDirectories: ['legacy-api'], modules: [{ name: 'legacy', path: 'old' }], enableDiagnostics: true };
  neutralSettings = { apiDirectories: [], modules: [{ name: 'neutral', path: 'src' }], enableDiagnostics: false };
  onChange({ affectsConfiguration: section => section === 'angelscript' });
  assert.deepEqual(instance.notifications.at(-1).params.settings.coppercubeAngelScript, {
    apiDirectories: [],
    defaultApiDirectories: fs.existsSync(path.join(__dirname, 'api', 'as.predefined'))
      ? [path.join(__dirname, 'api', 'as.predefined')] : [],
    modules: [{ name: 'neutral', path: 'src' }],
    analyzeOnChange: false,
    enableDiagnostics: false,
    maxCompletionItems: 123
  });
  const notificationCount = instance.notifications.length;
  onChange({ affectsConfiguration: () => false });
  assert.equal(instance.notifications.length, notificationCount);

  quickPickResponses.push(items => {
    assert.ok(!items.some(item => item.label === 'Remove legacy-api'));
    return { value: 'save' };
  });
  await commands.get('coppercubeAngelScript.configureApiDirectories')();
  assert.deepEqual(neutralSettings.apiDirectories, []);
  assert.deepEqual(settings.apiDirectories, ['legacy-api']);

  quickPickResponses.push(items => {
    assert.ok(items.some(item => item.label === 'Edit neutral'));
    return { value: 'save' };
  });
  await commands.get('coppercubeAngelScript.configureModules')();
  assert.deepEqual(neutralSettings.modules, [{ name: 'neutral', path: 'src' }]);
  assert.deepEqual(settings.modules, [{ name: 'legacy', path: 'old' }]);

  settings = {};
  neutralSettings = {};
  quickPickResponses.push({ value: 'save' });
  await commands.get('coppercubeAngelScript.configureApiDirectories')();
  assert.deepEqual(neutralSettings.apiDirectories, ['global-neutral']);
  assert.equal(settings.apiDirectories, undefined);
  await extension.deactivate();

  neutralSettings = { apiDirectories: ['startup-api'], analyzeOnChange: false };
  await extension.activate({ extensionPath: __dirname, subscriptions: [] });
  assert.deepEqual(instance.clientOptions.initializationOptions.coppercubeAngelScript, {
    apiDirectories: ['startup-api'],
    defaultApiDirectories: [],
    modules: [],
    analyzeOnChange: false,
    enableDiagnostics: false,
    maxCompletionItems: 123
  });
  await extension.deactivate();
});

const builtWorker = resolveWorkerSource();

test('packaged native worker is bundled and starts the C++ LSP over stdio', {
  skip: !builtWorker || !fs.existsSync(builtWorker)
}, async () => {
  const temporaryDirectory = fs.mkdtempSync(path.join(__dirname, '.worker-bundle-test-'));
  const bundleDirectory = path.join(temporaryDirectory, 'bin', 'windows-x64');
  const workspace = path.join(temporaryDirectory, 'workspace');
  const engineScripts = path.join(workspace, 'Engine');
  const sharedScripts = path.join(workspace, 'shared');
  const gameScripts = path.join(workspace, 'game');
  fs.mkdirSync(engineScripts, { recursive: true });
  fs.mkdirSync(sharedScripts, { recursive: true });
  fs.mkdirSync(gameScripts, { recursive: true });
  fs.writeFileSync(path.join(engineScripts, 'runtime.as'), 'class RuntimeHelper { int value; }\n');
  fs.writeFileSync(path.join(sharedScripts, 'shared.as'), 'class SharedThing { int value; }\n');
  const sourcePath = path.join(gameScripts, 'main.as');
  fs.writeFileSync(sourcePath,
    'class HintThing { int value; }\nclass HintOwner {\n  HintOwner() { auto count = 42; auto@ object = HintThing(); }\n  ~HintOwner() { auto destroyed = true; }\n}\nvoid useShared(SharedThing@ value) {}\n');
  let child;
  try {
    const bundledWorker = copyWorker(builtWorker, bundleDirectory, temporaryDirectory);
    assert.ok(fs.existsSync(bundledWorker));

    child = spawn(bundledWorker, ['--stdio'], { stdio: ['pipe', 'pipe', 'pipe'] });
    let errors = '';
    const output = await new Promise((resolve, reject) => {
      let output = Buffer.alloc(0);
      const timeout = setTimeout(() => {
        child.kill();
        reject(new Error(`Bundled native worker timed out: ${errors}`));
      }, 10000);
      child.stdout.on('data', chunk => {
        output = Buffer.concat([output, chunk]);
      });
      child.stderr.on('data', chunk => { errors += chunk.toString('utf8'); });
      child.once('error', error => { clearTimeout(timeout); reject(error); });
      child.once('close', code => {
        clearTimeout(timeout);
        if (code !== 0) reject(new Error(`Bundled native worker exited ${code}: ${errors}`));
        else resolve(output);
      });
      const frame = message => {
        const body = Buffer.from(JSON.stringify(message));
        return Buffer.concat([Buffer.from(`Content-Length: ${body.length}\r\n\r\n`), body]);
      };
      child.stdin.end(Buffer.concat([
        frame({ jsonrpc: '2.0', id: 1, method: 'initialize', params: {
          rootUri: pathToFileURL(workspace).href,
          initializationOptions: { coppercubeAngelScript: {
            apiDirectories: [],
            modules: [
              { name: 'ASRuntimeHelpers', path: 'Engine' },
              { name: 'game', paths: ['shared', 'game'], dependsOn: ['ASRuntimeHelpers'] }
            ],
            analyzeOnChange: true,
            enableDiagnostics: true,
            maxCompletionItems: 500
          } }
        } }),
        frame({ jsonrpc: '2.0', method: 'initialized', params: {} }),
        frame({ jsonrpc: '2.0', method: 'textDocument/didOpen', params: { textDocument: {
          uri: pathToFileURL(sourcePath).href,
          languageId: 'angelscript',
          version: 1,
          text: fs.readFileSync(sourcePath, 'utf8')
        } } }),
        frame({ jsonrpc: '2.0', id: 2, method: 'textDocument/inlayHint', params: {
          textDocument: { uri: pathToFileURL(sourcePath).href },
          range: { start: { line: 0, character: 0 }, end: { line: 5, character: 0 } }
        } }),
        frame({ jsonrpc: '2.0', id: 3, method: 'shutdown', params: null }),
        frame({ jsonrpc: '2.0', method: 'exit' })
      ]));
    });
    const responses = new Map();
    let offset = 0;
    while (offset < output.length) {
      const separator = output.indexOf('\r\n\r\n', offset);
      if (separator < 0) break;
      const header = output.subarray(offset, separator).toString('ascii');
      const length = Number(header.match(/Content-Length:\s*(\d+)/i)?.[1]);
      const bodyStart = separator + 4;
      if (!Number.isFinite(length) || output.length < bodyStart + length) break;
      const message = JSON.parse(output.subarray(bodyStart, bodyStart + length).toString('utf8'));
      if (message.id !== undefined) responses.set(message.id, message);
      offset = bodyStart + length;
    }
    assert.equal(responses.get(1).result.serverInfo.name, 'AngelScript Language Server');
    assert.deepEqual(responses.get(2).result.map(hint => hint.label), [': int', ': HintThing@', ': bool']);
    assert.equal(responses.get(3).result, null);
    const protocolText = output.toString('utf8');
    assert.ok(protocolText.includes("AngelScript module 'ASRuntimeHelpers' compiled successfully"));
    assert.ok(protocolText.includes("AngelScript module 'game' compiled successfully"));
  } finally {
    if (child && child.exitCode === null && child.signalCode === null) {
      await new Promise(resolve => {
        child.once('close', resolve);
        child.kill();
      });
    }
    fs.rmSync(temporaryDirectory, { recursive: true, force: true });
  }
});
