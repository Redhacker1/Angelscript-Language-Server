const fs = require('node:fs');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

const DEFAULT_MODULES = ['scripting/Engine', 'scripting/shared', 'scripting/game'];
const IGNORED_DIRECTORIES = new Set(['.git', 'node_modules', 'cmake-build-debug', 'out', 'build']);

function normalizePath(filePath) {
  const normalized = path.resolve(filePath);
  return process.platform === 'win32' ? normalized.toLowerCase() : normalized;
}

function collectFiles(directory) {
  try {
    if (fs.statSync(directory).isFile()) return /\.(?:as|asc|asapi|predefined)$/i.test(directory) ? [directory] : [];
  } catch { return []; }
  const result = [];
  let entries;
  try { entries = fs.readdirSync(directory, { withFileTypes: true }); }
  catch { return result; }
  for (const entry of entries) {
    if (entry.isDirectory()) {
      if (!IGNORED_DIRECTORIES.has(entry.name.toLowerCase())) result.push(...collectFiles(path.join(directory, entry.name)));
    } else if (entry.isFile() && /\.(?:as|asc|asapi|predefined)$/i.test(entry.name)) {
      result.push(path.join(directory, entry.name));
    }
  }
  return result;
}

function maskCommentsAndStrings(text) {
  // Keep newlines and offsets intact while blanking tokens that could be
  // mistaken for declarations by the tolerant regex-based scanner.
  const chars = text.split('');
  let state = 'code';
  for (let index = 0; index < chars.length; index += 1) {
    const current = chars[index];
    const next = chars[index + 1];
    if (state === 'lineComment') {
      if (current === '\n' || current === '\r') state = 'code';
      else chars[index] = ' ';
      continue;
    }
    if (state === 'blockComment') {
      if (current === '*' && next === '/') {
        chars[index] = ' ';
        chars[index + 1] = ' ';
        index += 1;
        state = 'code';
      } else if (current !== '\n' && current !== '\r') chars[index] = ' ';
      continue;
    }
    if (state === 'singleString' || state === 'doubleString') {
      if (current === '\\') {
        chars[index] = ' ';
        if (next !== undefined && next !== '\n' && next !== '\r') {
          chars[index + 1] = ' ';
          index += 1;
        }
      } else if ((state === 'singleString' && current === "'") || (state === 'doubleString' && current === '"')) {
        chars[index] = ' ';
        state = 'code';
      } else if (current !== '\n' && current !== '\r') chars[index] = ' ';
      continue;
    }
    if (current === '/' && next === '/') {
      chars[index] = ' ';
      chars[index + 1] = ' ';
      index += 1;
      state = 'lineComment';
    } else if (current === '/' && next === '*') {
      chars[index] = ' ';
      chars[index + 1] = ' ';
      index += 1;
      state = 'blockComment';
    } else if (current === "'") {
      chars[index] = ' ';
      state = 'singleString';
    } else if (current === '"') {
      chars[index] = ' ';
      state = 'doubleString';
    }
  }
  return chars.join('');
}

function closingBrace(code, open) {
  let depth = 1;
  for (let index = open + 1; index < code.length; index += 1) {
    if (code[index] === '{') depth += 1;
    else if (code[index] === '}' && --depth === 0) return index + 1;
  }
  return code.length;
}

function findRegions(code, pattern) {
  const regions = [];
  let match;
  while ((match = pattern.exec(code))) {
    const open = pattern.lastIndex - 1;
    regions.push({ name: match[1], keywordOffset: match.index, start: open + 1, end: closingBrace(code, open) });
  }
  return regions;
}

function classOwnerAt(offset, classRegions) {
  return classRegions
    .filter(region => region.start <= offset && offset < region.end)
    .sort((left, right) => (left.end - left.start) - (right.end - right.start))[0]?.name || '';
}

function namespaceAt(offset, namespaceRegions) {
  return namespaceRegions
    .filter(region => region.start <= offset && offset < region.end)
    .sort((left, right) => left.start - right.start)
    .map(region => region.name)
    .join('::');
}

function scanSource(filePath, text) {
  // This fallback is deliberately lexical rather than a second compiler. Its
  // scope ranges and source locations remain useful when edits do not compile.
  const symbols = [];
  const code = maskCommentsAndStrings(text);
  const classRegions = findRegions(code, /\b(?:class|interface|struct)\s+([A-Za-z_]\w*)[^;{}]*\{/g);
  const namespaceRegions = findRegions(code, /\bnamespace\s+([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\{/g);
  const add = (name, kind, detail, offset, length, owner = '', type = '', metadata = {}) => {
    const before = text.slice(0, offset);
    const line = before.split('\n').length - 1;
    const lineStart = before.lastIndexOf('\n') + 1;
    symbols.push({
      name,
      kind,
      detail,
      owner,
      path: filePath,
      uri: pathToFileURL(filePath).toString(),
      line,
      startCharacter: offset - lineStart,
      endCharacter: offset - lineStart + length,
      type,
      offset,
      ...metadata
    });
  };

  const typePattern = /\b(class|interface|struct|enum|funcdef|namespace)\s+([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)/g;
  let match;
  while ((match = typePattern.exec(code))) {
    const kinds = { class: 'class', interface: 'interface', struct: 'struct', enum: 'enum', funcdef: 'funcdef', namespace: 'namespace' };
    const offset = match.index + match[0].lastIndexOf(match[2]);
    const namespace = namespaceAt(offset, namespaceRegions);
    const region = classRegions.find(candidate => candidate.name === match[2] && candidate.keywordOffset === match.index);
    const namespaceRegion = namespaceRegions.find(candidate => candidate.name === match[2] && candidate.keywordOffset === match.index);
    add(match[2], kinds[match[1]], `${match[0]}${namespace ? ` in ${namespace}` : ''}`, offset, match[2].length, namespace,
      match[2], region || namespaceRegion ? { scopeStart: (region || namespaceRegion).start, scopeEnd: (region || namespaceRegion).end } : {});
  }

  const functionRegions = [];
  const functionPattern = /(?:^|[;{}\n])\s*((?:(?:shared|external|private|protected|final|abstract|const)\s+)*(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*(?:\s*<[^;{}()]*>)?(?:\s*[@&])?(?:\s*const)?(?:\s*\[\])?)\s+([A-Za-z_]\w*)\s*\(([^;{}]*)\)\s*(?:const\s*)?(?:;|\{)/gm;
  while ((match = functionPattern.exec(code))) {
    const signature = `${match[1].trim()} ${match[2]}(${match[3].trim()})`;
    const nameOffset = match.index + match[0].lastIndexOf(match[2]);
    const owner = classOwnerAt(nameOffset, classRegions);
    const namespace = namespaceAt(nameOffset, namespaceRegions);
    const scopeOwner = owner || namespace;
    add(match[2], owner ? 'method' : 'function', `${signature}${namespace ? ` in ${namespace}` : ''}`, nameOffset, match[2].length,
      scopeOwner, match[1].trim(), { scopeOwner, returnType: match[1].trim() });
    const terminator = match[0].trimEnd().at(-1);
    const openBrace = terminator === '{' ? match.index + match[0].lastIndexOf('{') : -1;
    if (openBrace >= 0) {
      functionRegions.push({ start: openBrace + 1, end: closingBrace(code, openBrace), name: match[2], declarationStart: match.index, scopeOwner });
    }
    for (const parameter of match[3].matchAll(/(?:^|,|\s)((?:const\s+)?(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*(?:\s*<[^>]+>)?(?:\s*[@&])?)\s+([A-Za-z_]\w*)\s*(?=,|$)/g)) {
      const parameterOffset = match.index + match[0].indexOf(match[3]) + parameter.index + parameter[0].lastIndexOf(parameter[2]);
      const body = functionRegions.find(region => region.declarationStart === match.index);
      add(parameter[2], 'parameter', `${parameter[1].trim()} ${parameter[2]}`, parameterOffset, parameter[2].length, match[2], parameter[1].trim(),
        body ? { scopeStart: body.start, scopeEnd: body.end, scopeOwner: body.scopeOwner } : {});
    }
  }

  const variablePattern = /(?:^|[;{}\n])\s*((?:(?:const|shared|external|private|protected)\s+)*(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*(?:\s*<[^;{}()]*>)?(?:\s*[@&])?(?:\s*\[\])?)\s+([A-Za-z_]\w*)\s*(?:=\s*[^;{}]*)?;/gm;
  while ((match = variablePattern.exec(code))) {
    const nameOffset = match.index + match[0].lastIndexOf(match[2]);
    const functionRegion = functionRegions.find(region => nameOffset > region.start && nameOffset < region.end);
    const owner = classOwnerAt(nameOffset, classRegions);
    const namespace = namespaceAt(nameOffset, namespaceRegions);
    const type = match[1].trim();
    const kind = functionRegion ? 'variable' : owner ? 'property' : 'variable';
    const scopeOwner = functionRegion?.scopeOwner || owner || namespace;
    const scope = functionRegion || classRegions.find(region => region.name === owner && region.start <= nameOffset && nameOffset < region.end);
    add(match[2], kind, `${type} ${match[2]}`, nameOffset, match[2].length, functionRegion?.name || owner || namespace, type,
      { scopeOwner, ...(scope ? { scopeStart: scope.start, scopeEnd: scope.end } : {}) });
  }

  const enumPattern = /\benum\s+[A-Za-z_]\w*\s*\{([^}]*)\}/g;
  while ((match = enumPattern.exec(code))) {
    const enumName = text.slice(match.index, match.index + match[0].indexOf('{')).match(/\b[A-Za-z_]\w*\s*$/)?.[0].trim();
    if (!enumName) continue;
    const owner = classOwnerAt(match.index, classRegions);
    for (const value of match[1].matchAll(/\b([A-Za-z_]\w*)\s*(?:=\s*[^,]+)?/g)) {
      const offset = match.index + match[0].indexOf(match[1]) + value.index;
      add(value[1], 'enumValue', `${enumName}::${value[1]}`, offset, value[1].length, enumName || owner, enumName);
    }
  }

  return symbols;
}

function ownersMatch(left, right) {
  if (!left || !right) return left === right;
  const first = left.toLowerCase();
  const second = right.toLowerCase();
  return first === second || first.endsWith(`::${second}`) || second.endsWith(`::${first}`);
}

function detailsMatch(left, right) {
  return left.replace(/\s+/g, '') === right.replace(/\s+/g, '');
}

function baseTypeName(type, indexed = false) {
  if (typeof type !== 'string') return undefined;
  const normalized = type.replace(/\b(?:const|in|out|inout)\b/g, '').replace(/[@&]/g, '').trim();
  const array = normalized.match(/^(?:array)\s*<([\s\S]*)>$/i);
  if (array) return indexed ? baseTypeName(array[1], true) : 'array';
  if (/\[\]$/.test(normalized)) return indexed ? baseTypeName(normalized.replace(/\[\]$/, ''), true) : 'array';
  return normalized.match(/[A-Za-z_]\w*(?:::[A-Za-z_]\w*)*/)?.[0];
}

function offsetAt(text, position) {
  let offset = 0;
  for (let line = 0; line < position.line; line += 1) {
    const newline = text.indexOf('\n', offset);
    if (newline < 0) return text.length;
    offset = newline + 1;
  }
  const newline = text.indexOf('\n', offset);
  const lineEnd = newline < 0 ? text.length : newline - (text[newline - 1] === '\r' ? 1 : 0);
  return Math.min(offset + position.character, lineEnd);
}

function currentClassOwner(index, text, position, currentUri) {
  const offset = offsetAt(text, position);
  return index.filter(symbol => symbol.kind === 'class' && symbol.uri === currentUri &&
      Number.isInteger(symbol.scopeStart) && symbol.scopeStart <= offset && offset < symbol.scopeEnd)
    .sort((left, right) => (left.scopeEnd - left.scopeStart) - (right.scopeEnd - right.scopeStart))[0]?.name || '';
}

function currentNamespaceOwner(index, text, position, currentUri) {
  const offset = offsetAt(text, position);
  const regions = index.filter(symbol => symbol.kind === 'namespace' && symbol.uri === currentUri &&
      Number.isInteger(symbol.scopeStart) && symbol.scopeStart <= offset && offset < symbol.scopeEnd)
    .sort((left, right) => left.scopeStart - right.scopeStart);
  let namespace = '';
  for (const region of regions) {
    namespace = region.owner ? `${region.owner}::${region.name}` : region.name;
  }
  return namespace;
}

function resolveVariable(index, name, text, position, currentUri) {
  // Resolve nearest in-scope locals first, then the current class and namespace;
  // this avoids same-name declarations elsewhere winning editor requests.
  const offset = offsetAt(text, position);
  const classOwner = currentClassOwner(index, text, position, currentUri);
  const namespaceOwner = currentNamespaceOwner(index, text, position, currentUri);
  const named = index.filter(symbol => symbol.name === name && ['parameter', 'variable', 'property'].includes(symbol.kind));
  const local = named.filter(symbol => symbol.uri === currentUri && ['parameter', 'variable'].includes(symbol.kind) &&
    Number.isInteger(symbol.scopeStart) && symbol.scopeStart <= offset && offset < symbol.scopeEnd && symbol.offset <= offset)
    .sort((left, right) => (left.scopeEnd - left.scopeStart) - (right.scopeEnd - right.scopeStart) || right.offset - left.offset)[0];
  if (local) return local;
  const member = named.find(symbol => symbol.kind === 'property' && classOwner && ownersMatch(symbol.owner, classOwner));
  if (member) return member;
  return named.find(symbol => symbol.kind === 'variable' && !symbol.scopeOwner && !symbol.owner) ||
    named.find(symbol => symbol.kind === 'variable' && symbol.owner && namespaceOwner && ownersMatch(symbol.owner, namespaceOwner) && !symbol.scopeStart) ||
    named.find(symbol => symbol.kind === 'variable' && symbol.uri === currentUri && !symbol.scopeStart);
}

function receiverContext(before) {
  return before.match(/((?:this|[A-Za-z_]\w*)(?:\s*(?:\[[^\]]*\])?(?:\s*\.\s*[A-Za-z_]\w*(?:\s*\[[^\]]*\])?)*)\s*)\.\s*([A-Za-z_]\w*)?$/);
}

function resolveReceiverType(index, receiver, text, position, currentUri) {
  // Resolve simple dotted/indexed chains only. Arbitrary expressions require
  // semantic expression typing and intentionally fall back to no receiver.
  const segments = receiver.match(/[A-Za-z_]\w*(?:\s*\[[^\]]*\])?/g) || [];
  if (!segments.length) return undefined;
  let type;
  for (let indexInChain = 0; indexInChain < segments.length; indexInChain += 1) {
    const segment = segments[indexInChain].trim();
    const name = segment.replace(/\s*\[[^\]]*\]/g, '');
    const indexed = segment.includes('[');
    if (indexInChain === 0 && name === 'this') {
      type = currentClassOwner(index, text, position, currentUri);
      continue;
    }
    if (indexInChain === 0) {
      type = resolveVariable(index, name, text, position, currentUri)?.type;
    } else {
      const owner = baseTypeName(type);
      const member = index.find(symbol => symbol.name === name && ownersMatch(symbol.owner || '', owner || '') &&
        ['property', 'method'].includes(symbol.kind));
      type = member?.kind === 'method' ? (member.returnType || member.type) : member?.type;
    }
    type = baseTypeName(type, indexed);
  }
  return type;
}

function visibleSymbols(index, text, position, currentUri) {
  const owner = currentClassOwner(index, text, position, currentUri);
  const namespace = currentNamespaceOwner(index, text, position, currentUri);
  const offset = offsetAt(text, position);
  return index.filter(symbol => {
    if (symbol.kind === 'parameter')
      return symbol.uri === currentUri && symbol.scopeStart <= offset && offset < symbol.scopeEnd && symbol.offset <= offset;
    if (symbol.kind === 'variable' && Number.isInteger(symbol.scopeStart))
      return symbol.uri === currentUri && symbol.scopeStart <= offset && offset < symbol.scopeEnd && symbol.offset <= offset;
    if (symbol.kind === 'variable' && symbol.owner)
      return namespace && ownersMatch(symbol.owner, namespace);
    if (symbol.kind === 'function' && symbol.owner)
      return namespace && ownersMatch(symbol.owner, namespace);
    if (symbol.kind === 'property' || symbol.kind === 'method')
      return owner && ownersMatch(symbol.owner || '', owner);
    return true;
  });
}

function expectedType(index, before, prefix, text, position, currentUri) {
  const expression = before.slice(0, Math.max(0, before.length - prefix.length));
  const declared = expression.match(/\b((?:const\s+)?(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*(?:\s*<[^;{}()]*>)?(?:\s*[@&])?(?:\s*\[\])?)\s+[A-Za-z_]\w*\s*=\s*$/);
  if (declared) return declared[1];
  const assignment = expression.match(/\b([A-Za-z_]\w*)\s*=\s*$/);
  return assignment ? resolveVariable(index, assignment[1], text, position, currentUri)?.type : undefined;
}

function typeCompatibility(expected, actual) {
  if (!expected || !actual) return 0;
  const normalize = value => value.replace(/\b(?:const|in|out|inout)\b/g, '').replace(/[@&\s]/g, '').toLowerCase();
  const expectedType = normalize(expected);
  const actualType = normalize(actual);
  if (expectedType === actualType) return 200;
  const numericRanks = { int8: 1, uint8: 1, int16: 2, uint16: 2, int: 3, uint: 3, int32: 3, uint32: 3, int64: 4, uint64: 4, float: 5, double: 6 };
  const expectedRank = numericRanks[expectedType];
  const actualRank = numericRanks[actualType];
  if (!expectedRank || !actualRank) return 0;
  const actualInteger = /^(?:u?int(?:8|16|32|64)?)$/.test(actualType);
  const expectedFloat = /^(?:float|double)$/.test(expectedType);
  if (actualRank <= expectedRank && (actualType.startsWith('u') === expectedType.startsWith('u') || expectedFloat) || actualInteger && expectedFloat)
    return 80;
  return -30;
}

function reflectedLocation(symbol, textByPath) {
  if (!symbol.path || !Number.isInteger(symbol.row) || symbol.row < 1) return null;
  const source = textByPath.get(normalizePath(symbol.path));
  if (!source) return null;
  const lineNumber = symbol.row - 1;
  const line = source.text.split(/\r?\n/)[lineNumber];
  if (line === undefined) return null;
  const escapedName = symbol.name.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
  const namePattern = new RegExp(`\\b${escapedName}\\b`, 'g');
  let match;
  let offset = -1;
  while ((match = namePattern.exec(line))) offset = match.index;
  if (offset < 0) return null;
  return {
    path: source.path,
    uri: pathToFileURL(source.path).toString(),
    line: lineNumber,
    startCharacter: offset,
    endCharacter: offset + symbol.name.length
  };
}

function mergeReflectedSymbols(sourceSymbols, reflectedSymbols, textByPath) {
  // Reflection has stronger signatures/types, while the lexical scan often
  // supplies the source location that AngelScript does not report for natives.
  const result = sourceSymbols.map(symbol => ({ ...symbol }));
  const usedSourceSymbols = new Set();
  for (const reflected of reflectedSymbols) {
    if (!reflected || typeof reflected.name !== 'string' || typeof reflected.detail !== 'string') continue;
    const candidates = result.map((symbol, index) => ({ symbol, index })).filter(({ symbol }) =>
      symbol.name === reflected.name && symbol.kind === reflected.kind && ownersMatch(symbol.owner || '', reflected.owner || ''));
    candidates.sort((left, right) => {
      const score = candidate => {
        const symbol = candidate.symbol;
        let value = usedSourceSymbols.has(candidate.index) ? -1000 : 0;
        if (reflected.path && normalizePath(symbol.path) === normalizePath(reflected.path)) value += 100;
        if (reflected.row > 0 && symbol.line === reflected.row - 1) value += 80;
        if (detailsMatch(symbol.detail, reflected.detail)) value += 60;
        return value;
      };
      return score(right) - score(left);
    });
    const match = candidates[0];
    if (match && (!usedSourceSymbols.has(match.index) || candidates.length === 1)) {
      usedSourceSymbols.add(match.index);
      const location = reflectedLocation(reflected, textByPath);
      result[match.index] = {
        ...match.symbol,
        ...(location || {}),
        detail: reflected.detail,
        type: reflected.type || match.symbol.type,
        returnType: reflected.returnType || match.symbol.returnType,
        isReflected: true
      };
      continue;
    }

    const location = reflectedLocation(reflected, textByPath);
    result.push({
      ...reflected,
      owner: reflected.owner || '',
      type: reflected.type || '',
      path: location?.path || '',
      uri: location?.uri || '',
      line: location?.line ?? -1,
      startCharacter: location?.startCharacter ?? -1,
      endCharacter: location?.endCharacter ?? -1,
      isReflected: true
    });
  }
  return result;
}

function createSymbolIndex({ rootPath, documents, apiDirectories = ['api_native'], modules = [], reflectedSymbols = [] }) {
  const textByPath = new Map();
  const moduleDirectories = modules.length ? modules.flatMap(module => [...(module.paths || []), ...(module.path ? [module.path] : [])]) : DEFAULT_MODULES;
  for (const directory of [...apiDirectories, ...moduleDirectories]) {
    const absolute = path.resolve(rootPath, directory);
    for (const filePath of collectFiles(absolute)) {
      if (!textByPath.has(normalizePath(filePath))) {
        try { textByPath.set(normalizePath(filePath), { path: filePath, text: fs.readFileSync(filePath, 'utf8') }); }
        catch { /* A file can disappear during indexing. */ }
      }
    }
  }
  for (const document of documents.values()) {
    textByPath.set(normalizePath(document.path), { path: document.path, text: document.text });
  }
  const sourceSymbols = [...textByPath.values()].flatMap(source => scanSource(source.path, source.text));
  return mergeReflectedSymbols(sourceSymbols, reflectedSymbols, textByPath);
}

function wordAt(text, position) {
  const lines = text.split(/\r?\n/);
  const line = lines[Math.max(0, Math.min(position.line, lines.length - 1))] || '';
  const cursor = Math.max(0, Math.min(position.character, line.length));
  const start = line.slice(0, cursor).search(/[A-Za-z_][A-Za-z0-9_]*$/);
  if (start < 0) return { word: '', line, start: cursor, end: cursor };
  let end = cursor;
  while (end < line.length && /[A-Za-z0-9_]/.test(line[end])) end += 1;
  return { word: line.slice(start, end), line, start, end };
}

function symbolsAt(index, word) {
  if (!word) return [];
  return index.filter(symbol => symbol.name === word);
}

function bestSymbol(index, symbols, text, position, currentUri) {
  if (!symbols.length) return undefined;
  const { word, start } = wordAt(text, position);
  const line = text.split(/\r?\n/)[position.line] || '';
  const offset = offsetAt(text, { ...position, character: start });
  const declaredHere = symbols.find(symbol => symbol.uri === currentUri && Number.isInteger(symbol.offset) &&
    symbol.offset <= offset && offset < symbol.offset + symbol.name.length);
  if (declaredHere) return declaredHere;

  const before = line.slice(0, start);
  const qualifier = before.match(/([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)::$/);
  if (qualifier) {
    const qualified = symbols.find(symbol => symbol.owner && ownersMatch(symbol.owner, qualifier[1]));
    if (qualified) return qualified;
  }

  const member = receiverContext(before);
  if (member) {
    const receiverType = resolveReceiverType(index, member[1], text, position, currentUri);
    const resolvedMember = symbols.find(symbol => receiverType && ownersMatch(symbol.owner || '', receiverType) &&
      ['property', 'method'].includes(symbol.kind));
    if (resolvedMember) return resolvedMember;
  }

  const variable = resolveVariable(index, word, text, position, currentUri);
  if (variable) return variable;

  const owner = currentClassOwner(index, text, position, currentUri);
  if (owner) {
    const memberSymbol = symbols.find(symbol => ['property', 'method'].includes(symbol.kind) && ownersMatch(symbol.owner || '', owner));
    if (memberSymbol) return memberSymbol;
  }

  const sameFile = symbols.filter(symbol => symbol.uri === currentUri);
  if (sameFile.length) {
    return sameFile.sort((left, right) => {
      const leftOffset = Number.isInteger(left.offset) ? left.offset : left.line * 100000;
      const rightOffset = Number.isInteger(right.offset) ? right.offset : right.line * 100000;
      return Math.abs(leftOffset - offset) - Math.abs(rightOffset - offset);
    })[0];
  }
  return symbols.find(symbol => !symbol.owner) || symbols[0];
}

function completionItems(index, text, position, currentUri = '') {
  const before = (text.split(/\r?\n/)[position.line] || '').slice(0, position.character);
  const prefix = (before.match(/[A-Za-z_][A-Za-z0-9_]*$/) || [''])[0];
  const replacement = wordAt(text, position);
  const replacementRange = {
    start: { line: position.line, character: replacement.start },
    end: { line: position.line, character: replacement.end }
  };
  const member = receiverContext(before);
  let candidates;
  if (member) {
    const typeName = resolveReceiverType(index, member[1], text, position, currentUri);
    candidates = typeName
      ? index.filter(symbol => ownersMatch(symbol.owner || '', typeName) && ['method', 'property'].includes(symbol.kind))
      : [];
  } else {
    const qualifier = before.slice(0, Math.max(0, before.length - prefix.length));
    const namespace = qualifier.match(/([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)::$/);
    candidates = namespace
      ? index.filter(symbol => ownersMatch(symbol.owner || '', namespace[1]))
      : visibleSymbols(index, text, position, currentUri);
  }
  const kind = { method: 2, function: 3, variable: 6, property: 10, parameter: 6, class: 7, interface: 8, struct: 22, enum: 13, enumValue: 20, funcdef: 25, namespace: 9 };
  const unique = new Map();
  // Ranking is a preference, not type checking: exact/prefix matches and a
  // simple assignment's expected type influence order without filtering items.
  const expected = expectedType(index, before, prefix, text, position, currentUri);
  const query = prefix.toLowerCase();
  const ranked = [];
  for (const symbol of candidates) {
    const name = symbol.name.toLowerCase();
    const matchAt = query ? name.indexOf(query) : 0;
    if (matchAt < 0) continue;
    const key = `${symbol.name}\n${symbol.detail}`;
    if (unique.has(key)) continue;
    const item = {
      label: symbol.name,
      kind: kind[symbol.kind] || 6,
      detail: symbol.detail,
      documentation: symbol.owner ? `${symbol.kind} of ${symbol.owner}` : symbol.kind
    };
    const matchScore = !query ? 1000 : matchAt === 0 ? 10000 : 4000 - matchAt;
    const typeScore = typeCompatibility(expected, symbol.returnType || symbol.type);
    const scopeScore = ['parameter', 'variable', 'property', 'method'].includes(symbol.kind) ? 10 : 0;
    ranked.push({ item, score: matchScore + typeScore + scopeScore, key });
    unique.set(key, true);
  }
  ranked.sort((left, right) => right.score - left.score || left.item.label.localeCompare(right.item.label));
  return ranked.slice(0, 500).map(({ item, score }) => ({
    ...item,
    filterText: prefix || item.label,
    textEdit: { range: replacementRange, newText: item.label },
    sortText: `${String(Math.max(0, 999999 - score)).padStart(6, '0')}_${item.label.toLowerCase()}`
  }));
}

function hover(index, text, position, currentUri = '') {
  const { word } = wordAt(text, position);
  const symbols = symbolsAt(index, word);
  if (!symbols.length) return null;
  const symbol = bestSymbol(index, symbols, text, position, currentUri);
  return {
    contents: { kind: 'markdown', value: `\`\`\`angelscript\n${symbol.detail}\n\`\`\`\n\n${symbol.kind}${symbol.owner ? ` of \`${symbol.owner}\`` : ''}` },
    range: {
      start: { line: position.line, character: wordAt(text, position).start },
      end: { line: position.line, character: wordAt(text, position).end }
    }
  };
}

function definition(index, text, position, currentUri = '') {
  const { word } = wordAt(text, position);
  const symbols = symbolsAt(index, word);
  const symbol = bestSymbol(index, symbols, text, position, currentUri);
  return symbol?.uri && symbol.line >= 0 ? [{
    uri: symbol.uri,
    range: {
      start: { line: symbol.line, character: symbol.startCharacter },
      end: { line: symbol.line, character: symbol.endCharacter }
    }
  }] : null;
}

module.exports = { createSymbolIndex, completionItems, hover, definition, scanSource, wordAt, mergeReflectedSymbols };
