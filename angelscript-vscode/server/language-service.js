const path = require('node:path');
const fs = require('node:fs');
const net = require('node:net');
const { fileURLToPath, pathToFileURL } = require('node:url');
const { createSymbolIndex, completionItems, hover, definition } = require('./symbol-index');
const COMPLETION_TRIGGER_CHARACTERS = [
  ...'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_', '.', ':', '@'
];

// AngelScript reports UTF-8 byte columns; LSP positions count UTF-16 code units.
function byteColumnToUtf16(line, byteColumn) {
  const byteOffset = Math.max(0, byteColumn);
  let bytes = 0;
  let characters = 0;
  for (const codePoint of line) {
    const length = Buffer.byteLength(codePoint, 'utf8');
    if (bytes + length > byteOffset) break;
    bytes += length;
    characters += codePoint.length;
  }
  return characters;
}

function applyContentChanges(text, changes) {
  let result = text;
  for (const change of changes || []) {
    if (!change.range) {
      result = change.text;
      continue;
    }
    const lines = result.split('\n');
    const offsetAt = position => {
      const targetLine = Math.max(0, Math.min(position.line, lines.length - 1));
      let offset = 0;
      for (let index = 0; index < targetLine; index += 1) {
        offset += lines[index].length + 1;
      }
      const lineLength = lines[targetLine].endsWith('\r') ? lines[targetLine].length - 1 : lines[targetLine].length;
      return offset + Math.max(0, Math.min(position.character, lineLength));
    };
    const start = offsetAt(change.range.start);
    const end = offsetAt(change.range.end);
    result = result.slice(0, start) + change.text + result.slice(end);
  }
  return result;
}

function diagnosticFromAnalysis(diagnostic, sourceText) {
  const uri = pathToFileURL(path.resolve(diagnostic.path)).toString();
  const lines = (sourceText || '').split(/\r?\n/);
  const lineNumber = Math.max(0, Math.min((diagnostic.row || 1) - 1, lines.length - 1));
  const line = lines[lineNumber] || '';
  const character = Math.max(0, Math.min(byteColumnToUtf16(line, Math.max(0, (diagnostic.column || 1) - 1)), line.length));
  const endCharacter = Math.min(line.length, character + (line.codePointAt(character) > 0xffff ? 2 : 1));
  return {
    uri,
    diagnostic: {
      range: {
        start: { line: lineNumber, character },
        end: { line: lineNumber, character: endCharacter }
      },
      severity: diagnostic.severity === 2 ? 2 : 1,
      source: 'AngelScript',
      message: diagnostic.message || 'AngelScript compiler diagnostic.'
    }
  };
}

/**
 * Creates a transport-independent LSP service. The host passes parsed JSON-RPC
 * messages to handleMessage and writes each message emitted by sendMessage to
 * its own transport (stdio, IPC, a socket, or an in-process bridge).
 */
function createLanguageService(sendMessage, options = {}) {
  if (typeof sendMessage !== 'function')
    throw new TypeError('createLanguageService requires a JSON-RPC message callback.');
  let rootPath = process.cwd();
  let workerPort = 43892;
  let apiDirectories = ['api_native', 'as.predefined'];
  let modules = [];
  let analysisDelay = 300;
  let pendingWorkerRequest;
  let documents = new Map();
  let reflectedSymbols = [];
  let publishedUris = new Set();
  let analysisTimer;
  let retryTimer;
  let analysisRunning = false;
  let analysisDirty = false;
  let shutdownRequested = false;
  let initialized = false;
  let exited = false;
  let revision = 0;
  let workerUnavailableNotified = false;
  let lastWorkerError = '';
  let clientCapabilities = {};
  let fileWatchersRegistered = false;
  let nextClientRequestId = 0;
  const pendingClientRequests = new Map();

  const send = message => sendMessage(message);

  const notify = (method, params) => send({ jsonrpc: '2.0', method, params });

  const log = (message, type = 3) => notify('window/logMessage', { type, message });

  const reply = (id, result) => send({ jsonrpc: '2.0', id, result });

  const replyError = (id, code, message) => send({ jsonrpc: '2.0', id, error: { code, message } });

  function requestClient(method, params, onResponse) {
    const id = `angelscript-${++nextClientRequestId}`;
    pendingClientRequests.set(id, onResponse);
    send({ jsonrpc: '2.0', id, method, params });
  }

  function registerFileWatchers() {
    if (fileWatchersRegistered || clientCapabilities.workspace?.didChangeWatchedFiles?.dynamicRegistration !== true)
      return;
    fileWatchersRegistered = true;
    requestClient('client/registerCapability', {
      registrations: [{
        id: 'coppercube-angelscript-source-and-api-watcher',
        method: 'workspace/didChangeWatchedFiles',
        registerOptions: {
          watchers: [{ globPattern: '**/*.{as,asc,asapi,predefined}', kind: 7 }]
        }
      }]
    }, response => {
      if (response.error) {
        fileWatchersRegistered = false;
        log(`Could not register AngelScript source/API file watches: ${response.error.message || 'client rejected registration'}`, 2);
      }
    });
  }

  function configure(initializationOptions = {}) {
    const previousPort = workerPort;
    if (Number.isInteger(initializationOptions.workerPort) && initializationOptions.workerPort > 0 && initializationOptions.workerPort <= 65535)
      workerPort = initializationOptions.workerPort;
    apiDirectories = Array.isArray(initializationOptions.apiDirectories)
      ? initializationOptions.apiDirectories.filter(value => typeof value === 'string')
      : ['api_native', 'as.predefined'];
    modules = Array.isArray(initializationOptions.modules)
      ? initializationOptions.modules.filter(value => value &&
        (typeof value.path === 'string' || (Array.isArray(value.paths) && value.paths.every(path => typeof path === 'string'))))
      : [];
    analysisDelay = Number.isFinite(initializationOptions.analysisDelay)
      ? Math.max(0, Math.min(3000, initializationOptions.analysisDelay))
      : 300;
    if (previousPort !== workerPort) {
      workerUnavailableNotified = false;
      lastWorkerError = '';
      stopWorker();
    }
  }

  // The TCP worker is a separate compiler process; this service only owns one
  // request at a time and leaves framing/stdio concerns to its host adapter.
  function requestAnalysis(payload) {
    return new Promise((resolve, reject) => {
      if (pendingWorkerRequest) {
        reject(new Error('The AngelScript worker already has a request in progress.'));
        return;
      }
      const port = workerPort;
      const socket = net.createConnection({ host: '127.0.0.1', port });
      let responseBuffer = '';
      let responseBytes = 0;
      let settled = false;
      const finish = (error, result) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        pendingWorkerRequest = undefined;
        socket.destroy();
        if (error) reject(error);
        else resolve(result);
      };
      const unavailable = message => Object.assign(new Error(message), { workerUnavailable: true });
      const timer = setTimeout(() => finish(unavailable('AngelScript worker analysis timed out.')), options.workerTimeout || 60000);
      pendingWorkerRequest = { finish };
      socket.setEncoding('utf8');
      socket.on('connect', () => socket.write(`${JSON.stringify(payload)}\n`));
      socket.on('data', chunk => {
        responseBytes += Buffer.byteLength(chunk, 'utf8');
        if (responseBytes > 64 * 1024 * 1024) {
          finish(new Error('AngelScript worker response exceeded the 64 MiB limit.'));
          return;
        }
        responseBuffer += chunk;
        const newline = responseBuffer.indexOf('\n');
        if (newline < 0) return;
        try { finish(null, JSON.parse(responseBuffer.slice(0, newline))); }
        catch (error) { finish(new Error(`Invalid AngelScript worker response: ${error.message}`)); }
      });
      socket.on('error', error => finish(unavailable(`Could not connect to AngelScript worker at 127.0.0.1:${port}. Start the worker and check coppercubeAngelScript.workerPort. ${error.message}`)));
      socket.on('close', () => finish(unavailable('AngelScript worker connection closed before a response.')));
    });
  }

  function stopWorker() {
    pendingWorkerRequest?.finish(new Error('AngelScript worker connection stopped.'));
  }

  function publish(diagnostics) {
    const grouped = new Map();
    for (const diagnostic of diagnostics) {
      if (!diagnostic || typeof diagnostic.path !== 'string' || !diagnostic.path) continue;
      const diagnosticPath = path.resolve(rootPath, diagnostic.path);
      const comparePath = value => process.platform === 'win32' ? value.toLowerCase() : value;
      const document = [...documents.values()].find(item => comparePath(path.resolve(item.path)) === comparePath(diagnosticPath));
      const converted = diagnosticFromAnalysis({ ...diagnostic, path: diagnosticPath }, document?.text ?? safeRead(diagnosticPath));
      if (document) converted.uri = document.uri;
      if (!grouped.has(converted.uri)) grouped.set(converted.uri, []);
      grouped.get(converted.uri).push(converted.diagnostic);
    }
    for (const uri of publishedUris) {
      if (!grouped.has(uri)) notify('textDocument/publishDiagnostics', { uri, diagnostics: [] });
    }
    for (const [uri, items] of grouped) {
      notify('textDocument/publishDiagnostics', { uri, diagnostics: items });
    }
    publishedUris = new Set(grouped.keys());
  }

  function safeRead(filePath) {
    try {
      return fs.readFileSync(filePath, 'utf8');
    } catch {
      return '';
    }
  }

  function getSymbols() {
    return createSymbolIndex({ rootPath, documents, apiDirectories, modules, reflectedSymbols });
  }

  function documentText(uri) {
    const open = documents.get(uri);
    return open ? open.text : safeRead(fileURLToPath(uri));
  }

  function handleLanguageRequest(message) {
    const params = message.params || {};
    const uri = params.textDocument?.uri;
    const text = uri ? documentText(uri) : '';
    const index = getSymbols();
    switch (message.method) {
      case 'textDocument/completion':
        reply(message.id, { isIncomplete: false, items: completionItems(index, text, params.position || { line: 0, character: 0 }, uri) });
        return true;
      case 'textDocument/hover':
        reply(message.id, hover(index, text, params.position || { line: 0, character: 0 }, uri));
        return true;
      case 'textDocument/definition':
        reply(message.id, definition(index, text, params.position || { line: 0, character: 0 }, uri));
        return true;
      case 'textDocument/documentSymbol': {
        const kinds = { method: 6, function: 12, parameter: 13, class: 5, interface: 11, struct: 23, enum: 10, funcdef: 12, namespace: 3 };
        reply(message.id, index.filter(symbol => symbol.uri === uri && symbol.line >= 0).map(symbol => ({
          name: symbol.name,
          kind: kinds[symbol.kind] || 13,
          containerName: symbol.owner || undefined,
          location: { uri: symbol.uri, range: {
            start: { line: symbol.line, character: symbol.startCharacter },
            end: { line: symbol.line, character: symbol.endCharacter }
          } }
        })));
        return true;
      }
      case 'workspace/symbol': {
        const query = params.query || '';
        const kinds = { method: 6, function: 12, class: 5, interface: 11, struct: 23, enum: 10, namespace: 3 };
        reply(message.id, index.filter(symbol => symbol.uri && symbol.line >= 0 && symbol.name.includes(query)).slice(0, 500).map(symbol => ({
          name: symbol.name,
          kind: kinds[symbol.kind] || 13,
          containerName: symbol.owner || undefined,
          location: { uri: symbol.uri, range: {
            start: { line: symbol.line, character: symbol.startCharacter },
            end: { line: symbol.line, character: symbol.endCharacter }
          } }
        })));
        return true;
      }
      default: return false;
    }
  }

  // Revisions prevent a slow worker response from publishing diagnostics for
  // an older overlay. Dirty edits are coalesced into a follow-up analysis.
  async function runAnalysis() {
    analysisRunning = true;
    do {
      analysisDirty = false;
      const currentRevision = revision;
      const openDocuments = [...documents.values()].map(document => ({ path: document.path, text: document.text }));
      try {
        const result = await requestAnalysis({ root: rootPath, openDocuments, apiDirectories, modules });
        if (shutdownRequested || currentRevision !== revision) continue;
        workerUnavailableNotified = false;
        lastWorkerError = '';
        if (!result || result.error || !Array.isArray(result.diagnostics)) {
          throw new Error(`AngelScript analysis failed: ${result?.error || 'invalid worker response'}`);
        }
        reflectedSymbols = Array.isArray(result.symbols) ? result.symbols : [];
        publish(result.diagnostics);
      } catch (error) {
        if (!shutdownRequested && currentRevision === revision) {
          if (error.workerUnavailable) {
            if (!workerUnavailableNotified) {
              workerUnavailableNotified = true;
              notify('window/showMessage', { type: 2, message: `${error.message} Start the standalone worker on port ${workerPort}.` });
            }
            if (error.message !== lastWorkerError) {
              lastWorkerError = error.message;
              log(error.message, 1);
            }
            if (!retryTimer) retryTimer = setTimeout(() => {
              retryTimer = undefined;
              scheduleAnalysis(0);
            }, options.retryDelay || 1000);
          } else {
            log(error.message, 1);
          }
        }
      }
    } while (analysisDirty && !analysisTimer && !shutdownRequested);
    analysisRunning = false;
  }

  function scheduleAnalysis(delay = analysisDelay) {
    if (shutdownRequested) return;
    reflectedSymbols = [];
    if (retryTimer) clearTimeout(retryTimer);
    retryTimer = undefined;
    revision += 1;
    if (analysisRunning) analysisDirty = true;
    if (analysisTimer) clearTimeout(analysisTimer);
    analysisTimer = setTimeout(() => {
      analysisTimer = undefined;
      if (analysisRunning) {
        analysisDirty = true;
        return;
      }
      void runAnalysis();
    }, delay);
  }

  function openDocument(params) {
    const item = params.textDocument;
    if (!item || item.uri?.startsWith('file:') !== true) return;
    documents.set(item.uri, {
      uri: item.uri,
      path: fileURLToPath(item.uri),
      version: item.version,
      text: item.text || ''
    });
    scheduleAnalysis();
  }

  function changeDocument(params) {
    const item = params.textDocument;
    const document = item && documents.get(item.uri);
    if (!document) return;
    document.text = applyContentChanges(document.text, params.contentChanges);
    document.version = item.version;
    scheduleAnalysis();
  }

  function closeDocument(params) {
    const uri = params.textDocument?.uri;
    if (uri) documents.delete(uri);
    scheduleAnalysis();
  }

  function handleNotification(message) {
    switch (message.method) {
      case 'initialized':
        registerFileWatchers();
        scheduleAnalysis();
        break;
      case 'textDocument/didOpen': openDocument(message.params || {}); break;
      case 'textDocument/didChange': changeDocument(message.params || {}); break;
      case 'textDocument/didClose': closeDocument(message.params || {}); break;
      case 'textDocument/didSave': scheduleAnalysis(); break;
      case 'workspace/didChangeWatchedFiles': {
        const relevantFilesChanged = (message.params?.changes || []).filter(change => {
          if (typeof change.uri !== 'string' || !change.uri.startsWith('file:')) return false;
          const extension = path.extname(fileURLToPath(change.uri)).toLowerCase();
          return ['.as', '.asc', '.asapi', '.predefined'].includes(extension);
        });
        if (relevantFilesChanged.length) {
          if (relevantFilesChanged.some(change => {
            const extension = path.extname(fileURLToPath(change.uri)).toLowerCase();
            return extension === '.asapi' || extension === '.predefined';
          })) stopWorker();
          scheduleAnalysis();
        }
        break;
      }
      case 'workspace/didChangeConfiguration':
        if (message.params?.settings?.coppercubeAngelScript) {
          configure(message.params.settings.coppercubeAngelScript);
          scheduleAnalysis();
        }
        break;
      case 'exit':
        exited = true;
        if (analysisTimer) clearTimeout(analysisTimer);
        if (retryTimer) clearTimeout(retryTimer);
        stopWorker();
        options.onExit?.(shutdownRequested ? 0 : 1);
        shutdownRequested = true;
        break;
    }
  }

  function handleRequest(message) {
    if (shutdownRequested) {
      replyError(message.id, -32600, 'Server has shut down.');
      return;
    }
    if (!initialized && message.method !== 'initialize') {
      replyError(message.id, -32002, 'Server not initialized.');
      return;
    }
    switch (message.method) {
      case 'initialize': {
        if (initialized) {
          replyError(message.id, -32600, 'Server already initialized.');
          break;
        }
        const params = message.params || {};
        const rootUri = params.rootUri || params.workspaceFolders?.[0]?.uri;
        if (rootUri?.startsWith('file:')) rootPath = fileURLToPath(rootUri);
        clientCapabilities = params.capabilities || {};
        configure(params.initializationOptions || {});
        initialized = true;
        reply(message.id, {
          capabilities: {
            textDocumentSync: 2,
          completionProvider: { triggerCharacters: COMPLETION_TRIGGER_CHARACTERS },
            hoverProvider: true,
            definitionProvider: true,
            documentSymbolProvider: true,
            workspaceSymbolProvider: true,
            workspace: { workspaceFolders: { supported: false, changeNotifications: false } }
          },
          serverInfo: { name: 'AngelScript Language Server', version: '0.5.1' }
        });
        break;
      }
      case 'shutdown':
        shutdownRequested = true;
        if (analysisTimer) clearTimeout(analysisTimer);
        if (retryTimer) clearTimeout(retryTimer);
        stopWorker();
        reply(message.id, null);
        break;
      default:
        if (!handleLanguageRequest(message)) replyError(message.id, -32601, `Method not found: ${message.method}`);
    }
  }

  function processMessage(message) {
    if (!message || typeof message !== 'object' || exited) return;
    if (typeof message.method !== 'string') {
      if (Object.prototype.hasOwnProperty.call(message, 'id')) {
        const onResponse = pendingClientRequests.get(message.id);
        if (onResponse) {
          pendingClientRequests.delete(message.id);
          onResponse(message);
        }
      }
      return;
    }
    if (Object.prototype.hasOwnProperty.call(message, 'id')) handleRequest(message);
    else if (message.method === 'exit' || (initialized && !shutdownRequested)) handleNotification(message);
  }

  function dispose() {
    if (exited) return;
    exited = true;
    shutdownRequested = true;
    if (analysisTimer) clearTimeout(analysisTimer);
    if (retryTimer) clearTimeout(retryTimer);
    stopWorker();
    pendingClientRequests.clear();
  }

  return {
    handleMessage: processMessage,
    getState: () => ({ rootPath, workerPort, documentCount: documents.size }),
    dispose,
    stop: dispose
  };
}

module.exports = { createLanguageService, applyContentChanges, byteColumnToUtf16, diagnosticFromAnalysis };
