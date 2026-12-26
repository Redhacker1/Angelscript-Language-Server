// Run with: node angelscript-lsp/benchmarks/large_workspace.js <worker executable> [api functions] [source files]
const fs = require('node:fs');
const path = require('node:path');
const { spawn } = require('node:child_process');
const { pathToFileURL } = require('node:url');
const { performance } = require('node:perf_hooks');

const worker = process.argv[2];
const apiCount = Number(process.argv[3] || 3000);
const sourceCount = Number(process.argv[4] || 100);
if (!worker || !Number.isInteger(apiCount) || apiCount < 1 || !Number.isInteger(sourceCount) || sourceCount < 1) {
    console.error('Usage: node large_workspace.js <worker executable> [positive api function count] [positive source file count]');
    process.exit(1);
}

const workspace = fs.mkdtempSync(path.join(__dirname, '.large-workspace-'));
const api = path.join(workspace, 'native.predefined');
const sources = path.join(workspace, 'scripts');
fs.mkdirSync(sources);
fs.writeFileSync(api, Array.from({ length: apiCount }, (_, i) => `int apiFunction${i}(int value);`).join('\n'));
for (let i = 0; i < sourceCount; ++i) {
    const text = Array.from({ length: 20 }, (_, j) => `int global${i}_${j} = ${j};`).join('\n');
    fs.writeFileSync(path.join(sources, `source${i}.as`), `${text}\n`);
}
const main = path.join(sources, 'main.as');
const text = 'void benchmark() { apiFunction0(1); int apiFunction = 1; }\n';
fs.writeFileSync(main, text);

const child = spawn(path.resolve(worker), ['--stdio'], { stdio: ['pipe', 'pipe', 'inherit'] });
let buffer = Buffer.alloc(0);
let nextId = 1;
const pending = new Map();
const fail = error => {
    for (const { reject } of pending.values()) reject(error);
    pending.clear();
};
child.on('error', fail);
child.on('exit', code => fail(new Error(`Worker exited (${code})`)));
child.stdout.on('data', data => {
    buffer = Buffer.concat([buffer, data]);
    for (;;) {
        const headerEnd = buffer.indexOf('\r\n\r\n');
        if (headerEnd < 0) return;
        const match = /(?:^|\r\n)Content-Length:\s*(\d+)/i.exec(buffer.subarray(0, headerEnd).toString());
        if (!match) return fail(new Error('Invalid worker frame'));
        const length = Number(match[1]);
        if (buffer.length < headerEnd + 4 + length) return;
        const message = JSON.parse(buffer.subarray(headerEnd + 4, headerEnd + 4 + length).toString());
        buffer = buffer.subarray(headerEnd + 4 + length);
        if (!pending.has(message.id)) continue;
        const { resolve, reject } = pending.get(message.id);
        pending.delete(message.id);
        if (message.error) reject(new Error(message.error.message));
        else resolve(message.result);
    }
});

function send(method, params, id) {
    const payload = JSON.stringify({ jsonrpc: '2.0', ...(id === undefined ? {} : { id }), method, params });
    child.stdin.write(`Content-Length: ${Buffer.byteLength(payload)}\r\n\r\n${payload}`);
}
function request(method, params) {
    const id = nextId++;
    return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject });
        send(method, params, id);
    });
}

async function run() {
    const start = performance.now();
    await request('initialize', { rootUri: pathToFileURL(workspace).href, capabilities: {},
        initializationOptions: { apiDirectories: [api], maxCompletionItems: 500 } });
    send('initialized', {});
    const uri = pathToFileURL(main).href;
    send('textDocument/didOpen', { textDocument: { uri, languageId: 'angelscript', version: 1, text } });
    const completion = await request('textDocument/completion', {
        textDocument: { uri }, position: { line: 0, character: text.lastIndexOf('apiFunction') + 11 }
    });
    const elapsed = performance.now() - start;
    if (!completion || !Array.isArray(completion.items) || completion.items.length < Math.min(apiCount, 500))
        throw new Error('Worker did not return the expected native API completion items');
    console.log(JSON.stringify({ apiFunctions: apiCount, sourceFiles: sourceCount + 1,
        startupAndCompletionMs: Math.round(elapsed), completionItems: completion.items.length }));
    await request('shutdown', null);
    send('exit', null);
    child.stdin.end();
}

const timeout = setTimeout(() => fail(new Error('Benchmark timed out')), 120000);
run().catch(error => { console.error(error.message); process.exitCode = 1; }).finally(() => {
    clearTimeout(timeout);
    child.kill();
    fs.rmSync(workspace, { recursive: true, force: true });
});