const { createLanguageService, applyContentChanges, byteColumnToUtf16, diagnosticFromAnalysis } = require('./language-service');

/**
 * Adapts the message-based language service to the standard LSP stdio framing.
 * Kept as the stable executable entry point for VS Code, LSP4IJ, and other
 * clients that launch a language server over stdin/stdout.
 */
function createServer(input = process.stdin, output = process.stdout, options = {}) {
  let buffer = Buffer.alloc(0);
  const service = createLanguageService(message => {
    const body = Buffer.from(JSON.stringify(message), 'utf8');
    output.write(`Content-Length: ${body.length}\r\n\r\n`);
    output.write(body);
  }, options);

  function parseMessages() {
    while (true) {
      const separator = buffer.indexOf('\r\n\r\n');
      if (separator < 0) return;
      const header = buffer.subarray(0, separator).toString('ascii');
      const match = header.match(/(?:^|\r\n)Content-Length:\s*(\d+)/i);
      if (!match) {
        buffer = buffer.subarray(separator + 4);
        continue;
      }
      const contentLength = Number(match[1]);
      const messageStart = separator + 4;
      if (buffer.length < messageStart + contentLength) return;
      const body = buffer.subarray(messageStart, messageStart + contentLength).toString('utf8');
      buffer = buffer.subarray(messageStart + contentLength);
      try {
        service.handleMessage(JSON.parse(body));
      } catch (error) {
        // Protocol errors go to stderr; stdout is reserved for framed LSP data.
        console.error(`Invalid language server message: ${error.message}`);
      }
    }
  }

  input.on('data', chunk => {
    buffer = Buffer.concat([buffer, Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk)]);
    parseMessages();
  });
  input.on('end', () => service.dispose());

  return {
    handleMessage: service.handleMessage,
    getState: service.getState,
    dispose: service.dispose,
    stop: service.dispose
  };
}

if (require.main === module) {
  createServer(process.stdin, process.stdout, { onExit: code => {
    process.exitCode = code;
    process.stdin.destroy();
  } });
}

module.exports = { createServer, createLanguageService, applyContentChanges, byteColumnToUtf16, diagnosticFromAnalysis };
