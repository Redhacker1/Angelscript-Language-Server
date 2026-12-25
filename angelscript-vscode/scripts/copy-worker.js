const fs = require('node:fs');
const path = require('node:path');

const extensionDirectory = path.resolve(__dirname, '..');
const toolingRoot = path.resolve(extensionDirectory, '..');
const workerRelativePath = path.join('tools', 'angelscript-lsp', 'AngelscriptLspWorker.exe');

function copyWorker(
  source = resolveWorkerSource(),
  destinationDirectory = path.resolve(__dirname, '..', 'bin', 'windows-x64'),
  extensionDirectory = path.resolve(__dirname, '..'),
  rootDirectory = toolingRoot
) {
  if (!isFile(source)) {
    if (source) {
      throw new Error(`ANGELSCRIPT_LSP_WORKER points to a missing worker executable or a non-file: ${source}`);
    }
    throw new Error(
      'No built AngelScript LSP worker was found. Build AngelscriptLspWorker or set ANGELSCRIPT_LSP_WORKER. ' +
      `Searched:\n${getWorkerCandidates(rootDirectory).join('\n')}`
    );
  }
  fs.mkdirSync(destinationDirectory, { recursive: true });
  fs.mkdirSync(extensionDirectory, { recursive: true });
  const destination = path.join(destinationDirectory, 'AngelscriptLspWorker.exe');
  if (path.resolve(source) !== path.resolve(destination)) fs.copyFileSync(source, destination);
  const configured = (process.env.ANGELSCRIPT_DEFAULT_API_DIRECTORIES || '')
    .split(';')
    .map(value => value.trim())
    .filter(Boolean);
  fs.writeFileSync(
    path.join(extensionDirectory, 'default-config.json'),
    JSON.stringify({ apiDirectories: configured }, null, 2) + '\n'
  );
  console.log(`Bundled native AngelScript LSP worker from ${source}`);
  return destination;
}

function getWorkerCandidates(rootDirectory = toolingRoot) {
  const extensionRelativePath = path.join('angelscript-vscode', 'bin', 'windows-x64', 'AngelscriptLspWorker.exe');
  return [
    path.join(rootDirectory, 'cmake-build-debug', workerRelativePath),
    path.join(rootDirectory, 'cmake-build-release', workerRelativePath),
    path.join(rootDirectory, 'build', workerRelativePath),
    path.join(rootDirectory, 'out', 'build', 'x64-debug', workerRelativePath),
    path.join(rootDirectory, 'out', 'build', 'x64-release', workerRelativePath),
    path.join(rootDirectory, extensionRelativePath)
  ];
}

function findBuiltWorker(rootDirectory = toolingRoot) {
  const candidates = getWorkerCandidates(rootDirectory);
  const bundledWorker = candidates[candidates.length - 1];
  const preferredBuilds = candidates.slice(0, 2).filter(isFile);
  const fallbackBuilds = candidates.slice(2, -1).filter(isFile);
  const comparableCandidates = preferredBuilds.length > 0
    ? [...preferredBuilds, ...(isFile(bundledWorker) ? [bundledWorker] : [])]
    : [...fallbackBuilds, ...(isFile(bundledWorker) ? [bundledWorker] : [])];
  if (comparableCandidates.length > 0) {
    return comparableCandidates.reduce((newest, candidate) =>
      fs.statSync(candidate).mtimeMs > fs.statSync(newest).mtimeMs ? candidate : newest
    );
  }
  return null;
}

function resolveWorkerSource(environment = process.env, rootDirectory = toolingRoot) {
  return environment.ANGELSCRIPT_LSP_WORKER || findBuiltWorker(rootDirectory);
}

function isFile(filePath) {
  if (typeof filePath !== 'string' || !filePath) return false;
  try {
    return fs.statSync(filePath).isFile();
  } catch {
    return false;
  }
}

if (require.main === module) copyWorker();

module.exports = { copyWorker, findBuiltWorker, getWorkerCandidates, resolveWorkerSource };