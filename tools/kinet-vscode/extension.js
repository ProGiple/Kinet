'use strict';

const fs = require('fs');
const path = require('path');
const os = require('os');
const { execFile } = require('child_process');

let vscode = null;
try {
    vscode = require('vscode');
} catch (_) {
    // Allows running pure indexer/parser/semantic-token tests directly under Node.js.
}

const BUILTIN_MARKS = [
    { name: 'no-gc', detail: 'Zero-GC mode: defaults locals to scoped and forbids GC allocations' },
    { name: 'packed', detail: 'Bit-packed frame layout with zero padding' },
    { name: 'data', detail: 'Generates getters/setters/equals/hashCode on class' },
    { name: 'setter', detail: 'Generates setter method for field' },
    { name: 'check-require', detail: 'Requires callers to handle exception in try or T~' },
    { name: 'auto-providing', detail: 'Automatically forwards provided context variables' },
    { name: 'full-split', detail: 'Requires exact tuple unpacking arity' },
    { name: 'repeatable', detail: 'Allows applying a mark multiple times on one target' },
    { name: 'applicate', detail: 'Restricts mark target kinds (Class, Field, Method, Param, Var)' },
    { name: 'native', detail: 'Marks a stdlib method implemented by the VM/runtime' },
    { name: 'controller', detail: 'HTTP controller base route mark' },
    { name: 'get', detail: 'HTTP GET route handler mark' },
    { name: 'post', detail: 'HTTP POST route handler mark' },
    { name: 'path', detail: 'Binds URL path parameter' },
    { name: 'body', detail: 'Binds HTTP request body parameter' },
    { name: 'async-thread', detail: 'Executes method or parameter on async thread' }
];

const KINET_KEYWORDS = [
    'namespace', 'import', 'class', 'frame', 'contract', 'lambda-contract', 'template',
    'enum', 'mark', 'mark-processor', 'props', 'sealed', 'embody', 'field', 'chain',
    'operator', 'constructor', 'destructor', 'construct', 'parent', 'extend', 'this',
    'lock', 'link', 'copy', 'safe', 'manual', 'scoped', 'provided', 'provide', 'arena',
    'argument', 'class-manage', 'override', 'async', 'wait', 'lazy', 'delete', 'fun',
    'require', 'ensure', 'defer', 'always', 'exception', 'when', 'that', 'other',
    'if', 'else-if', 'else', 'after', 'while', 'do', 'for', 'for-reverse', 'in',
    'step', 'try', 'return', 'break', 'proceed', 'loop', 'new', 'true', 'false',
    'null', 'any', 'as', 'public', 'private', 'protected', 'package-protected',
    'project-protected', 'api-protected', 'internal', 'extern', 'from', 'cpp',
    'shared', 'phase', 'prop', 'CAST', 'classOf', 'wordOf', 'nameOf', 'sizeOf'
];

const KINET_PRIMITIVES = [
    'int', 'long', 'short', 'byte', 'uint', 'ulong', 'ushort', 'ubyte',
    'float', 'double', 'bool', 'string', 'bit', 'sbit', 'none'
];

const KEYWORD_SET = new Set([...KINET_KEYWORDS, ...KINET_PRIMITIVES]);

const PROPS_KEYS = [
    { name: 'targetMode', detail: 'prop targetMode { link -arg m: any; m = TargetMode.VM | JIT | AOT; }', insert: 'prop targetMode { link -arg m: any; m = TargetMode.${1|VM,JIT,AOT|}; }' },
    { name: 'repositories', detail: 'prop repositories { link -arg list: string[]; list = ["https://github.com/myorg"]; }', insert: 'prop repositories { link -arg list: string[]; list = ["${1:https://github.com/myorg}"]; }' },
    { name: 'depends', detail: 'prop depends { link -arg list: string[]; list = ["libs/mylib", "github:owner/repo@v1.0.0"]; }', insert: 'prop depends { link -arg list: string[]; list = ["${1:libs/mylib}"]; }' },
    { name: 'plugins', detail: 'prop plugins { link -arg list: string[]; list = ["frameworks/myplugin", "github:owner/plugin"]; }', insert: 'prop plugins { link -arg list: string[]; list = ["${1:frameworks/myplugin}"]; }' },
    { name: 'entry', detail: 'prop entry { link -arg e: string; e = "App::main"; }', insert: 'prop entry { link -arg e: string; e = "${1:App::main}"; }' },
    { name: 'output', detail: 'prop output { link -arg p: string; p = "build/app"; }', insert: 'prop output { link -arg p: string; p = "${1:build/app}"; }' },
    { name: 'disableGC', detail: 'prop disableGC { link -arg v: bool; v = false | true; }', insert: 'prop disableGC { link -arg v: bool; v = ${1|false,true|}; }' },
    { name: 'checkInfiniteLoops', detail: 'prop checkInfiniteLoops { link -arg v: bool; v = true | false; }', insert: 'prop checkInfiniteLoops { link -arg v: bool; v = ${1|true,false|}; }' },
    { name: 'strictWarnings', detail: 'prop strictWarnings { link -arg v: bool; v = false | true; }', insert: 'prop strictWarnings { link -arg v: bool; v = ${1|false,true|}; }' },
    { name: 'strictUnknownMarks', detail: 'prop strictUnknownMarks { link -arg v: bool; v = true | false; }', insert: 'prop strictUnknownMarks { link -arg v: bool; v = ${1|true,false|}; }' },
    { name: 'maxStructuresPerFile', detail: 'prop maxStructuresPerFile { link -arg v: int; v = -1; }', insert: 'prop maxStructuresPerFile { link -arg v: int; v = ${1:-1}; }' }
];

const SEMANTIC_TOKEN_TYPES = [
    'namespace',     // 0
    'class',         // 1
    'struct',        // 2 (frame)
    'interface',     // 3 (contract / lambda-contract)
    'enum',          // 4
    'type',          // 5 (@Phase / generic type)
    'typeParameter', // 6
    'function',      // 7
    'method',        // 8
    'property',      // 9 (fields)
    'variable',      // 10 (locals)
    'parameter',     // 11 (-arg params)
    'decorator',     // 12 (*marks)
    'keyword'        // 13
];

const SEMANTIC_TOKEN_MODIFIERS = [
    'declaration',   // 0
    'readonly',      // 1 (lock)
    'static',        // 2 (class-manage)
    'modification'   // 3
];

/**
 * Parses `kn check --diag=compact --no-color` output into structured diagnostic objects.
 */
function parseDiagnosticsOutput(output) {
    const results = [];
    if (!output) return results;
    const lines = String(output).split(/\r?\n/);
    const re = /^(.*?):(\d+):(\d+):\s+(error|warning|note)(?:\[([^\]]+)\])?:\s+(.*)$/;
    for (const raw of lines) {
        const line = raw.trim();
        if (!line) continue;
        const m = re.exec(line);
        if (!m) continue;
        results.push({
            file: m[1],
            line: Math.max(1, parseInt(m[2], 10)),
            column: Math.max(1, parseInt(m[3], 10)),
            severity: m[4],
            code: m[5] || '',
            message: m[6]
        });
    }
    return results;
}

/**
 * Lightweight, fault-tolerant Kinet source parser for IDE symbol indexing.
 */
function parseKnSource(source, filePath) {
    const types = [];
    if (!source) return { namespace: '', types };

    const lines = source.split(/\r?\n/);
    let ns = '';
    for (const ln of lines) {
        const nm = /^\s*namespace\s+([A-Za-z_][A-Za-z0-9_.]*)\s*;/.exec(ln);
        if (nm) {
            ns = nm[1];
            break;
        }
    }

    const typeRe = /^\s*(?:(public|private|protected|package-protected|project-protected|api-protected|internal)\s+)?(?:(sealed)\s+)?(?:(scoped|safe|manual)\s+)?(class|frame|contract|lambda-contract|enum|mark-processor|mark)\s+([A-Za-z_][A-Za-z0-9_]*)(?:<([^>]+)>)?(?:\s*=[^;{]+)?\s*\{/;
    const fieldRe = /^\s*(?:(public|private|protected|package-protected|project-protected|api-protected|internal)\s+)?(?:(class-manage|lock|scoped|safe|manual)\s+)*field\s+([A-Za-z_][A-Za-z0-9_]*)\s*:\s*([^=;]+?)(?:\s*=.*)?;/;
    const methodHeadRe = /^\s*(?:(public|private|protected|package-protected|project-protected|api-protected|internal|override)\s+)?(?:(class-manage|async|lazy)\s+)*([A-Za-z_][A-Za-z0-9_-]*)(?:\s*\(([^)]*)\))?\s*\{/;
    const argRe = /^\s*(?:link\s+|provided\s+)?-arg\s+([A-Za-z_][A-Za-z0-9_]*)\s*:\s*([^=;]+?)(?:\s*=.*)?;/;

    let currentType = null;
    let currentMethod = null;
    let braceDepth = 0;
    let typeBraceDepth = 0;
    let methodBraceDepth = 0;
    let pendingNoGc = false;
    let pendingMarks = new Set();
    let pendingDocLines = [];

    const capitalizeField = (s) => s ? (s[0].toUpperCase() + s.slice(1)) : '';
    const addSynthMethod = (clsSym, name, returnType, params, isClassManage, lineNum) => {
        if (!clsSym.methods.some(m => m.name === name && m.params.length === params.length)) {
            clsSym.methods.push({
                name,
                returnType,
                access: 'public',
                phase: '',
                isClassManage,
                params,
                line: lineNum,
                endLine: lineNum
            });
        }
    };

    for (let i = 0; i < lines.length; i++) {
        const line = lines[i];
        const trimmed = line.trim();
        if (!trimmed) {
            if (!currentType) pendingDocLines = [];
            continue;
        }
        if (trimmed.startsWith('///')) {
            if (!currentType) pendingDocLines.push(trimmed.slice(3).trim());
            continue;
        }
        if (trimmed.startsWith('//')) {
            if (!currentType) pendingDocLines.push(trimmed.slice(2).trim());
            continue;
        }

        if (trimmed === '*no-gc') {
            pendingNoGc = true;
            pendingMarks.add('no-gc');
            continue;
        }
        if (/^\*[a-z][a-z0-9-]*/.test(trimmed)) {
            const mk = trimmed.slice(1).split(/[\s(<-]/)[0];
            pendingMarks.add(mk);
            continue;
        }

        const openCount = (line.match(/\{/g) || []).length;
        const closeCount = (line.match(/\}/g) || []).length;

        if (!currentType) {
            const tm = typeRe.exec(line);
            if (tm) {
                currentType = {
                    name: tm[5],
                    genericParams: tm[6] ? tm[6].trim() : '',
                    kind: tm[4],
                    access: tm[1] || 'private',
                    color: tm[3] || (pendingNoGc ? 'scoped' : ''),
                    isNoGc: pendingNoGc,
                    marks: new Set(pendingMarks),
                    doc: pendingDocLines.join('\n'),
                    namespace: ns,
                    fqn: ns ? `${ns}.${tm[5]}` : tm[5],
                    filePath,
                    line: i + 1,
                    endLine: lines.length,
                    fields: [],
                    methods: []
                };
                types.push(currentType);
                typeBraceDepth = braceDepth + 1;
            }
            pendingNoGc = false;
            pendingMarks.clear();
            pendingDocLines = [];
        } else if (braceDepth === typeBraceDepth) {
            const fm = fieldRe.exec(line);
            if (fm) {
                const fName = fm[3];
                const fType = fm[4].trim();
                const fLock = /\block\b/.test(line);
                const fStatic = /\bclass-manage\b/.test(line);
                currentType.fields.push({
                    name: fName,
                    type: fType,
                    access: fm[1] || 'private',
                    isLock: fLock,
                    isClassManage: fStatic,
                    line: i + 1
                });
                const hasGetter = currentType.marks.has('data') || currentType.marks.has('getter') ||
                                  pendingMarks.has('data') || pendingMarks.has('getter');
                const hasSetter = !fLock && (currentType.marks.has('data') || currentType.marks.has('setter') ||
                                  pendingMarks.has('data') || pendingMarks.has('setter'));
                if (hasGetter) {
                    addSynthMethod(currentType, 'get' + capitalizeField(fName), fType, [], fStatic, i + 1);
                }
                if (hasSetter) {
                    addSynthMethod(currentType, 'set' + capitalizeField(fName), 'none', [{ name: 'value', type: fType, isLock: false, line: i + 1 }], fStatic, i + 1);
                }
                pendingMarks.clear();
            } else {
                let phaseGuard = '';
                let cleanLine = line;
                const phMatch = /\b(?:shared\s+)?phase\s+([A-Za-z_][A-Za-z0-9_]*(?:\s*,\s*[A-Za-z_][A-Za-z0-9_]*)*)\s+/.exec(cleanLine);
                if (phMatch && cleanLine.includes('{')) {
                    phaseGuard = phMatch[1].replace(/\s+/g, '');
                    cleanLine = cleanLine.slice(0, phMatch.index) + cleanLine.slice(phMatch.index + phMatch[0].length);
                }
                const mm = methodHeadRe.exec(cleanLine);
                if (mm && !['if', 'else', 'else-if', 'while', 'for', 'for-reverse', 'when', 'try', 'after', 'arena', 'provide', 'defer', 'other', 'that'].includes(mm[3])) {
                    currentMethod = {
                        name: mm[3],
                        returnType: mm[4] ? mm[4].trim() : 'none',
                        access: mm[1] || 'private',
                        phase: phaseGuard,
                        isClassManage: cleanLine.includes('class-manage'),
                        params: [],
                        line: i + 1,
                        endLine: lines.length
                    };
                    currentType.methods.push(currentMethod);
                    methodBraceDepth = braceDepth + 1;
                }
                pendingMarks.clear();
            }
        } else if (currentMethod && braceDepth === methodBraceDepth) {
            const am = argRe.exec(line);
            if (am) {
                currentMethod.params.push({
                    name: am[1],
                    type: am[2].trim(),
                    isLock: /\block\b/.test(line),
                    line: i + 1
                });
            }
        }

        braceDepth += openCount - closeCount;
        if (currentMethod && braceDepth < methodBraceDepth) {
            currentMethod.endLine = i + 1;
            currentMethod = null;
        }
        if (currentType && braceDepth < typeBraceDepth) {
            currentType.endLine = i + 1;
            currentType = null;
        }
    }

    return { namespace: ns, types };
}

/**
 * Extracts local variables, loop variables, parameters, and enclosing class info at cursorLine (1-based).
 */
function extractContextSymbols(sourceText, cursorLine, filePath = '') {
    const parsed = parseKnSource(sourceText, filePath);
    const lines = sourceText.split(/\r?\n/);
    const maxLine = Math.min(lines.length, Math.max(1, cursorLine));

    let enclosingType = null;
    for (const t of parsed.types) {
        if (cursorLine >= t.line && cursorLine <= t.endLine) {
            enclosingType = t;
            break;
        }
    }

    let enclosingMethod = null;
    if (enclosingType) {
        for (const m of enclosingType.methods) {
            if (cursorLine >= m.line && cursorLine <= m.endLine) {
                enclosingMethod = m;
                break;
            }
        }
    }

    const locals = new Map();
    const params = new Map();

    if (enclosingMethod) {
        for (const p of enclosingMethod.params) {
            params.set(p.name, p);
        }
    }

    const startLine = enclosingMethod ? enclosingMethod.line : 1;
    const typedDeclRe = /^\s*(?:(?:scoped|safe|manual|lock|link)\s+)*([a-z_][A-Za-z0-9_]*)\s*:\s*([A-Za-z_][A-Za-z0-9_<>\[\]?~]*)/;
    const newInferRe = /^\s*(?:(?:scoped|safe|manual|lock)\s+)*([a-z_][A-Za-z0-9_]*)\s*=\s*new\s+([A-Za-z_][A-Za-z0-9_]*)/;
    const assignInferRe = /^\s*(?:(?:scoped|safe|manual|lock)\s+)*([a-z_][A-Za-z0-9_]*)\s*=\s*(.+);/;
    const forLoopRe = /\b(?:for|for-reverse)\s+([a-z_][A-Za-z0-9_]*)\s+in\b/;
    const asCastRe = /\bas\s+[A-Za-z_][A-Za-z0-9_]*\s+([a-z_][A-Za-z0-9_]*)\b/;

    const fieldNames = new Set(enclosingType ? enclosingType.fields.map(f => f.name) : []);

    for (let i = startLine - 1; i < maxLine; i++) {
        const ln = lines[i];
        let m = typedDeclRe.exec(ln);
        if (m && !KEYWORD_SET.has(m[1])) {
            locals.set(m[1], { name: m[1], type: m[2].trim(), isLock: /\block\b/.test(ln), line: i + 1 });
            continue;
        }
        m = newInferRe.exec(ln);
        if (m && !KEYWORD_SET.has(m[1]) && !fieldNames.has(m[1])) {
            locals.set(m[1], { name: m[1], type: m[2], isLock: /\block\b/.test(ln), line: i + 1 });
            continue;
        }
        m = assignInferRe.exec(ln);
        if (m && !KEYWORD_SET.has(m[1]) && !fieldNames.has(m[1]) && !locals.has(m[1]) && !params.has(m[1])) {
            let inferred = 'auto';
            const rhs = m[2].trim();
            if (/~\s*$/.test(rhs)) inferred = 'Exceptional<any>';
            else if (/^"/.test(rhs)) inferred = 'string';
            else if (/^(true|false)$/.test(rhs)) inferred = 'bool';
            else if (/^\d+\.\d+/.test(rhs)) inferred = 'double';
            else if (/^\d+L$/.test(rhs)) inferred = 'long';
            else if (/^\d+$/.test(rhs)) inferred = 'int';
            locals.set(m[1], { name: m[1], type: inferred, isLock: /\block\b/.test(ln), line: i + 1 });
        }
        const fm = forLoopRe.exec(ln);
        if (fm) {
            locals.set(fm[1], { name: fm[1], type: 'int', isLock: true, line: i + 1 });
        }
        const am = asCastRe.exec(ln);
        if (am) {
            locals.set(am[1], { name: am[1], type: 'casted', isLock: false, line: i + 1 });
        }
    }

    return { parsed, enclosingType, enclosingMethod, locals, params };
}

/**
 * Computes semantic tokens for Kinet source so variables, parameters, fields,
 * methods, types, namespaces, marks, and @Phases receive distinct colors.
 */
function computeSemanticTokens(sourceText, symbolIndex = []) {
    const parsed = parseKnSource(sourceText, '');
    const allTypes = [...parsed.types, ...symbolIndex];
    const typeKindMap = new Map();
    const knownMethodNames = new Set(['main', 'constructor', 'destructor', 'log', 'print', 'read', 'readLine', 'readInt', 'readLong', 'readDouble', 'readBool', 'equals', 'hashCode', 'throw', 'add', 'get', 'set', 'size', 'isEmpty', 'clear', 'contains', 'remove', 'removeAt', 'ensureCapacity', 'trimToSize', 'put', 'getOrDefault', 'containsKey', 'start', 'stop', 'elapsedMillis', 'arraycopy', 'sortInt']);
    for (const t of allTypes) {
        typeKindMap.set(t.name, t.kind);
        for (const m of t.methods) knownMethodNames.add(m.name);
    }

    const tokens = [];
    const lines = sourceText.split(/\r?\n/);
    let inBlockComment = false;

    for (let lineIdx = 0; lineIdx < lines.length; lineIdx++) {
        const line = lines[lineIdx];
        const ctx = extractContextSymbols(sourceText, lineIdx + 1, '');
        const fieldMap = new Map();
        const classMethodSet = new Set();
        if (ctx.enclosingType) {
            for (const f of ctx.enclosingType.fields) fieldMap.set(f.name, f);
            for (const m of ctx.enclosingType.methods) classMethodSet.add(m.name);
        }

        // Skip namespace/import lines separately as namespace tokens.
        const nsMatch = /^(\s*)(namespace|import)\s+([A-Za-z_][A-Za-z0-9_.*#!]*)/.exec(line);
        if (nsMatch && !inBlockComment) {
            const nsCol = nsMatch[1].length + nsMatch[2].length + 1;
            const rawPath = nsMatch[3].replace(/(\.\*|\*)$/, '');
            if (rawPath.length > 0) {
                tokens.push({ line: lineIdx, col: line.indexOf(nsMatch[3], nsCol - 1), len: rawPath.length, type: 0, mods: 0 });
            }
            continue;
        }

        let i = 0;
        let inString = false;
        let interpDepth = 0;

        while (i < line.length) {
            if (inBlockComment) {
                if (line[i] === '*' && line[i + 1] === '/') {
                    inBlockComment = false;
                    i += 2;
                } else {
                    i++;
                }
                continue;
            }
            if (!inString && line[i] === '/' && line[i + 1] === '/') {
                break;
            }
            if (!inString && line[i] === '/' && line[i + 1] === '*') {
                inBlockComment = true;
                i += 2;
                continue;
            }
            if (!inString && line[i] === '"') {
                inString = true;
                i++;
                continue;
            }
            if (inString) {
                if (line[i] === '\\') {
                    i += 2;
                    continue;
                }
                if (line[i] === '$' && line[i + 1] === '[' && interpDepth === 0) {
                    interpDepth = 1;
                    i += 2;
                    continue;
                }
                if (interpDepth > 0) {
                    if (line[i] === '[') interpDepth++;
                    else if (line[i] === ']') {
                        interpDepth--;
                        i++;
                        continue;
                    }
                    // Fall through to tokenize identifier inside `$[...]`!
                } else {
                    if (line[i] === '"') inString = false;
                    i++;
                    continue;
                }
            }

            // *mark
            if (line[i] === '*' && i + 1 < line.length && /[a-z]/.test(line[i + 1])) {
                let end = i + 1;
                while (end < line.length && /[a-z0-9-]/.test(line[end])) end++;
                tokens.push({ line: lineIdx, col: i, len: end - i, type: 12, mods: 0 });
                i = end;
                continue;
            }

            // @Phase
            if (line[i] === '@' && i + 1 < line.length && /[A-Z]/.test(line[i + 1])) {
                let end = i + 1;
                while (end < line.length && /[A-Za-z0-9_]/.test(line[end])) end++;
                tokens.push({ line: lineIdx, col: i, len: end - i, type: 5, mods: 0 });
                i = end;
                continue;
            }

            // Identifiers
            if (/[A-Za-z_]/.test(line[i])) {
                const start = i;
                let end = i + 1;
                while (end < line.length && /[A-Za-z0-9_]/.test(line[end])) end++;
                const word = line.slice(start, end);
                const prevChar = start > 0 ? line[start - 1] : '';
                const after = line.slice(end);

                if (prevChar === '-' && word === 'arg') {
                    i = end;
                    continue;
                }

                if (!KEYWORD_SET.has(word)) {
                    if (prevChar === '.') {
                        // Member access: method call (`<-` or known method) vs field/property
                        if (/^\s*<-/.test(after) || knownMethodNames.has(word) || classMethodSet.has(word)) {
                            tokens.push({ line: lineIdx, col: start, len: word.length, type: 8, mods: 0 });
                        } else {
                            tokens.push({ line: lineIdx, col: start, len: word.length, type: 9, mods: 0 });
                        }
                    } else if (/^[A-Z]/.test(word)) {
                        const tk = typeKindMap.get(word);
                        let tokenType = 1; // class
                        if (tk === 'frame') tokenType = 2;
                        else if (tk === 'contract' || tk === 'lambda-contract') tokenType = 3;
                        else if (tk === 'enum') tokenType = 4;
                        else if (word.length <= 2 && /^[A-Z][0-9]?$/.test(word)) tokenType = 6; // generic T, K, V
                        tokens.push({ line: lineIdx, col: start, len: word.length, type: tokenType, mods: 0 });
                    } else if (/^\s*(\([^)]*\)\s*)?\{/.test(after) && !/^\s*:\s*/.test(after)) {
                        // Method declaration
                        tokens.push({ line: lineIdx, col: start, len: word.length, type: 8, mods: 1 });
                    } else if (ctx.params.has(word)) {
                        const p = ctx.params.get(word);
                        tokens.push({ line: lineIdx, col: start, len: word.length, type: 11, mods: p.isLock ? 2 : 0 });
                    } else if (fieldMap.has(word)) {
                        const f = fieldMap.get(word);
                        tokens.push({ line: lineIdx, col: start, len: word.length, type: 9, mods: f.isLock ? 2 : 0 });
                    } else if (ctx.locals.has(word)) {
                        const lv = ctx.locals.get(word);
                        const isDecl = (lv.line === lineIdx + 1) ? 1 : 0;
                        const isRo = lv.isLock ? 2 : 0;
                        tokens.push({ line: lineIdx, col: start, len: word.length, type: 10, mods: isDecl | isRo });
                    } else if (/^\s*<-/.test(after) || classMethodSet.has(word)) {
                        tokens.push({ line: lineIdx, col: start, len: word.length, type: 8, mods: 0 });
                    }
                }
                i = end;
                continue;
            }

            i++;
        }
    }

    return tokens;
}

function collectKnFiles(dir, out = []) {
    if (!dir || !fs.existsSync(dir)) return out;
    let entries;
    try {
        entries = fs.readdirSync(dir, { withFileTypes: true });
    } catch (_) {
        return out;
    }
    for (const ent of entries) {
        if (ent.name === 'build' || ent.name === 'cmake-build-debug' || ent.name === '.git' || ent.name === 'node_modules') {
            continue;
        }
        const full = path.join(dir, ent.name);
        if (ent.isDirectory()) {
            collectKnFiles(full, out);
        } else if (ent.isFile() && ent.name.endsWith('.kn')) {
            out.push(full);
        }
    }
    return out;
}

function indexDirectory(dir, isStdlib = false) {
    const files = collectKnFiles(dir);
    const symbols = [];
    for (const f of files) {
        try {
            const src = fs.readFileSync(f, 'utf8');
            const parsed = parseKnSource(src, f);
            for (const t of parsed.types) {
                t.isStdlib = isStdlib;
                symbols.push(t);
            }
        } catch (_) {}
    }
    return symbols;
}

function computeAutoImportEdit(sourceText, typeSym, style = 'explicit') {
    if (!typeSym || !typeSym.namespace) return null;
    if (typeSym.namespace === 'kinet.core') return null;

    const lines = sourceText.split(/\r?\n/);
    const fileStem = typeSym.filePath ? path.basename(typeSym.filePath, '.kn') : typeSym.name;
    const fileImport = `import ${typeSym.namespace}.${fileStem};`;
    const explicitImport = fileStem === typeSym.name
        ? fileImport
        : `import ${typeSym.namespace}.${fileStem}#!${typeSym.name};`;
    const wildcardImport = `import ${typeSym.namespace}.*;`;
    const recursiveImport = `import ${typeSym.namespace}.*.*;`;

    for (const ln of lines) {
        const t = ln.trim();
        if (t === explicitImport || t === fileImport || t === wildcardImport || t === recursiveImport) return null;
        if (t === `namespace ${typeSym.namespace};`) return null;
    }

    const stmt = style === 'wildcard' ? wildcardImport : explicitImport;
    let insertLine = 0;
    for (let i = 0; i < lines.length; i++) {
        const t = lines[i].trim();
        if (t.startsWith('namespace ') || t.startsWith('import ')) {
            insertLine = i + 1;
        } else if (t && !t.startsWith('//') && !t.startsWith('/*')) {
            break;
        }
    }

    return {
        line: insertLine,
        text: `${stmt}\n`
    };
}

function resolveCompilerAndStdlib() {
    const cfg = vscode.workspace.getConfiguration('kinet');
    const folders = vscode.workspace.workspaceFolders || [];
    const root = folders.length > 0 ? folders[0].uri.fsPath : '';

    let compiler = (cfg.get('compilerPath') || '').trim();
    const knExe = process.platform === 'win32' ? 'kn.exe' : 'kn';
    const homeKn = path.join(os.homedir(), '.kinet', 'bin', knExe);
    const localBinKn = path.join(os.homedir(), '.local', 'bin', knExe);
    if (!compiler) {
        const candidates = [];
        if (root) {
            candidates.push(
                path.join(root, 'build', 'release', knExe),
                path.join(root, 'build', knExe),
                path.join(root, 'cmake-build-debug', knExe)
            );
        }
        candidates.push(homeKn, localBinKn);
        compiler = candidates.find(p => fs.existsSync(p)) || 'kn';
    }

    let stdlib = (cfg.get('stdlibPath') || '').trim();
    if (!stdlib && root) {
        const cand = path.join(root, 'stdlib');
        if (fs.existsSync(cand)) stdlib = cand;
    }
    if (!stdlib) {
        const homeStdlib = path.join(os.homedir(), '.kinet', 'stdlib');
        if (fs.existsSync(homeStdlib)) stdlib = homeStdlib;
    }
    if (!stdlib) {
        try {
            let binPath = compiler;
            if (!path.isAbsolute(binPath)) {
                const pathDirs = (process.env.PATH || '').split(path.delimiter);
                for (const d of pathDirs) {
                    const full = path.join(d, binPath);
                    if (fs.existsSync(full)) { binPath = full; break; }
                }
            }
            if (fs.existsSync(binPath)) {
                const realBin = fs.realpathSync(binPath);
                const repoStdlib = path.resolve(path.dirname(realBin), '..', '..', 'stdlib');
                const shareStdlib = path.resolve(path.dirname(realBin), '..', 'share', 'kinet', 'stdlib');
                if (fs.existsSync(repoStdlib)) stdlib = repoStdlib;
                else if (fs.existsSync(shareStdlib)) stdlib = shareStdlib;
            }
        } catch (_) {}
    }

    return { compiler, stdlib, root };
}

function readWorkspaceTargetMode(root) {
    if (!root) return 'VM';
    const propsPath = path.join(root, 'props.kn');
    if (!fs.existsSync(propsPath)) return 'VM';
    try {
        const src = fs.readFileSync(propsPath, 'utf8');
        const m = /TargetMode\.(VM|JIT|AOT)/.exec(src);
        if (m) return m[1];
    } catch (_) {}
    return 'VM';
}

function activate(context) {
    if (!vscode) return;

    const diagCollection = vscode.languages.createDiagnosticCollection('kinet');
    context.subscriptions.push(diagCollection);

    const statusBar = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 100);
    statusBar.command = 'kinet.run';
    statusBar.tooltip = 'Click to run current Kinet file';
    context.subscriptions.push(statusBar);

    let symbolIndex = [];
    const entryFilePaths = new Set();
    const decoEmitter = new vscode.EventEmitter();
    const fileDecoProvider = {
        onDidChangeFileDecorations: decoEmitter.event,
        provideFileDecoration(uri) {
            if (entryFilePaths.has(path.resolve(uri.fsPath))) {
                return new vscode.FileDecoration('▶', 'Kinet Entry Point (main)', new vscode.ThemeColor('charts.green'));
            }
            return undefined;
        }
    };
    context.subscriptions.push(decoEmitter, vscode.window.registerFileDecorationProvider(fileDecoProvider));

    function rebuildIndex() {
        const { stdlib, root } = resolveCompilerAndStdlib();
        const seenFiles = new Set();
        const next = [];
        const addFrom = (dir, isStdlib) => {
            if (!dir) return;
            for (const sym of indexDirectory(dir, isStdlib)) {
                const key = path.resolve(sym.filePath) + '#' + sym.fqn;
                if (seenFiles.has(key)) continue;
                seenFiles.add(key);
                next.push(sym);
            }
        };
        addFrom(stdlib, true);
        addFrom(root, false);
        symbolIndex = next;
        updateEntryFileIcons(next);
        updateStatusBar();
    }

    function updateEntryFileIcons(symbols) {
        try {
            entryFilePaths.clear();
            const themePath = path.join(__dirname, 'icons', 'kinet-icon-theme.json');
            const theme = fs.existsSync(themePath) ? JSON.parse(fs.readFileSync(themePath, 'utf8')) : null;
            const nextFileNames = { 'props.kn': '_kinet_props' };
            for (const sym of symbols) {
                if (sym.isStdlib || !sym.filePath) continue;
                const hasEntry = sym.methods && sym.methods.some(m => m.name === 'main' || m.name === 'startProgram');
                if (hasEntry) {
                    entryFilePaths.add(path.resolve(sym.filePath));
                    const base = path.basename(sym.filePath);
                    if (base !== 'props.kn') nextFileNames[base] = '_kinet_start';
                }
            }
            decoEmitter.fire(undefined);
            if (theme) {
                const nextJson = JSON.stringify({ ...theme, fileNames: nextFileNames }, null, 2) + '\n';
                const prevJson = fs.readFileSync(themePath, 'utf8');
                if (nextJson !== prevJson) {
                    fs.writeFileSync(themePath, nextJson, 'utf8');
                }
            }
        } catch (_) {}
    }

    function isKinetDoc(doc) {
        return doc && (doc.languageId === 'kinet' || doc.languageId === 'kinet-props');
    }

    function updateStatusBar() {
        const editor = vscode.window.activeTextEditor;
        if (editor && isKinetDoc(editor.document)) {
            const { root } = resolveCompilerAndStdlib();
            const mode = readWorkspaceTargetMode(root);
            statusBar.text = `$(zap) Kinet (${mode})`;
            statusBar.show();
        } else {
            statusBar.hide();
        }
    }

    function runCheckOnDocument(doc, useTempBuffer = false) {
        if (!isKinetDoc(doc)) return;
        const { compiler, stdlib, root } = resolveCompilerAndStdlib();
        let targetFile = doc.uri.fsPath;
        let tmpFile = null;

        if (useTempBuffer && doc.isDirty) {
            if (stdlib && path.resolve(doc.uri.fsPath).startsWith(path.resolve(stdlib) + path.sep)) {
                // Checking an unsaved stdlib file via /tmp would duplicate the on-disk stdlib module.
                return;
            }
            tmpFile = path.join(os.tmpdir(), `kinet_check_${process.pid}_${Date.now()}.kn`);
            fs.writeFileSync(tmpFile, doc.getText(), 'utf8');
            targetFile = tmpFile;
        }

        const env = { ...process.env };
        if (stdlib) env.KINET_STDLIB_DIR = stdlib;

        execFile(compiler, ['check', targetFile, '--diag=compact', '--no-color'], { cwd: path.dirname(doc.uri.fsPath), env }, (err, stdout, stderr) => {
            if (tmpFile) {
                try { fs.unlinkSync(tmpFile); } catch (_) {}
            }
            const combined = `${stdout || ''}\n${stderr || ''}`;
            const parsed = parseDiagnosticsOutput(combined);
            const docBase = path.basename(doc.uri.fsPath);
            const targetBase = path.basename(targetFile);
            const diags = parsed
                .filter(d => !d.file || path.basename(d.file) === docBase || path.basename(d.file) === targetBase)
                .map(d => {
                const lineIdx = Math.max(0, d.line - 1);
                const colIdx = Math.max(0, d.column - 1);
                const lineLen = lineIdx < doc.lineCount ? doc.lineAt(lineIdx).text.length : colIdx + 1;
                const range = new vscode.Range(lineIdx, colIdx, lineIdx, Math.max(colIdx + 1, lineLen));
                const sev = d.severity === 'warning'
                    ? vscode.DiagnosticSeverity.Warning
                    : (d.severity === 'note' ? vscode.DiagnosticSeverity.Information : vscode.DiagnosticSeverity.Error);
                const diag = new vscode.Diagnostic(range, d.message, sev);
                diag.source = 'kinet';
                if (d.code) diag.code = d.code;
                return diag;
            });
            diagCollection.set(doc.uri, diags);
        });
    }

    let checkTimer = null;
    function scheduleCheck(doc) {
        const cfg = vscode.workspace.getConfiguration('kinet');
        if (!cfg.get('autoCheckOnSave', true)) return;
        if (checkTimer) clearTimeout(checkTimer);
        checkTimer = setTimeout(() => runCheckOnDocument(doc, true), 350);
    }

    function runInTerminal(args) {
        const editor = vscode.window.activeTextEditor;
        if (!editor || !isKinetDoc(editor.document)) {
            vscode.window.showWarningMessage('Open a .kn file first.');
            return;
        }
        const doc = editor.document;
        const doExec = () => {
            const { compiler, stdlib } = resolveCompilerAndStdlib();
            let runDir = path.dirname(doc.uri.fsPath);
            let curDir = runDir;
            for (let up = 0; up < 8 && curDir; up++) {
                if (fs.existsSync(path.join(curDir, 'props.kn'))) {
                    runDir = curDir;
                    break;
                }
                const parentDir = path.dirname(curDir);
                if (!parentDir || parentDir === curDir) break;
                curDir = parentDir;
            }
            const termName = 'Kinet';
            let term = vscode.window.terminals.find(t => t.name === termName);
            if (!term) term = vscode.window.createTerminal({ name: termName, cwd: runDir });
            term.show(true);
            const envPrefix = stdlib ? `KINET_STDLIB_DIR="${stdlib}" ` : '';
            const quotedArgs = args.map(a => `"${a}"`).join(' ');
            term.sendText(`cd "${runDir}" && ${envPrefix}"${compiler}" ${quotedArgs}`);
        };
        if (doc.isDirty) doc.save().then(doExec);
        else doExec();
    }

    async function installKinetToolchain() {
        const cfg = vscode.workspace.getConfiguration('kinet');
        const extInstallScript = path.resolve(context.extensionPath, '..', '..', 'scripts', 'install.sh');
        const extInstallPs1 = path.resolve(context.extensionPath, '..', '..', 'scripts', 'install.ps1');
        const hasLocalScript = process.platform === 'win32'
            ? fs.existsSync(extInstallPs1)
            : fs.existsSync(extInstallScript);

        let term = vscode.window.terminals.find(t => t.name === 'Kinet Setup');
        if (!term) term = vscode.window.createTerminal({ name: 'Kinet Setup' });
        term.show(true);

        if (hasLocalScript) {
            if (process.platform === 'win32') {
                term.sendText(`powershell -ExecutionPolicy Bypass -File "${extInstallPs1}"`);
            } else {
                term.sendText(`bash "${extInstallScript}"`);
            }
            vscode.window.showInformationMessage('Installing Kinet toolchain into ~/.kinet...');
            return;
        }

        let repo = (cfg.get('releaseRepo') || '').trim();
        if (!repo) {
            repo = (await vscode.window.showInputBox({
                prompt: 'Enter the Kinet GitHub repository (owner/repo) to download the toolchain from',
                placeHolder: 'owner/kinet',
                ignoreFocusOut: true
            }) || '').trim();
            if (!repo) return;
            await cfg.update('releaseRepo', repo, vscode.ConfigurationTarget.Global);
        }

        if (process.platform === 'win32') {
            term.sendText(`$s = Join-Path $env:TEMP "kinet_install.ps1"; Invoke-WebRequest -Uri "https://raw.githubusercontent.com/${repo}/main/scripts/install.ps1" -OutFile $s; powershell -ExecutionPolicy Bypass -File $s -Repo "${repo}"`);
        } else {
            term.sendText(`curl -fsSL "https://raw.githubusercontent.com/${repo}/main/scripts/install.sh" | bash -s -- --repo "${repo}"`);
        }
        vscode.window.showInformationMessage(`Downloading and installing Kinet from github.com/${repo}...`);
    }

    function isCompilerAvailable() {
        const { compiler } = resolveCompilerAndStdlib();
        if (path.isAbsolute(compiler)) return fs.existsSync(compiler);
        const pathDirs = (process.env.PATH || '').split(path.delimiter);
        return pathDirs.some(d => fs.existsSync(path.join(d, compiler)));
    }

    let promptedMissingCompiler = false;
    function maybePromptMissingToolchain(doc) {
        if (promptedMissingCompiler || !isKinetDoc(doc) || isCompilerAvailable()) return;
        promptedMissingCompiler = true;
        vscode.window.showWarningMessage(
            'Kinet compiler (kn) was not found. Install the Kinet toolchain into ~/.kinet?',
            'Install Kinet Toolchain'
        ).then(choice => {
            if (choice === 'Install Kinet Toolchain') {
                installKinetToolchain();
            }
        });
    }

    context.subscriptions.push(
        vscode.commands.registerCommand('kinet.installToolchain', installKinetToolchain),
        vscode.commands.registerCommand('kinet.run', () => {
            const f = vscode.window.activeTextEditor?.document.uri.fsPath;
            if (f) runInTerminal(['run', f]);
        }),
        vscode.commands.registerCommand('kinet.runJit', () => {
            const f = vscode.window.activeTextEditor?.document.uri.fsPath;
            if (f) runInTerminal(['run', f, '--jit']);
        }),
        vscode.commands.registerCommand('kinet.buildAot', () => {
            const f = vscode.window.activeTextEditor?.document.uri.fsPath;
            if (f) runInTerminal(['build', f, '--aot']);
        }),
        vscode.commands.registerCommand('kinet.check', () => {
            const doc = vscode.window.activeTextEditor?.document;
            if (doc) runCheckOnDocument(doc, true);
        }),
        vscode.commands.registerCommand('kinet.createProps', async () => {
            const folders = vscode.workspace.workspaceFolders;
            if (!folders || folders.length === 0) return;
            const propsUri = vscode.Uri.file(path.join(folders[0].uri.fsPath, 'props.kn'));
            const content = `props ProjectProps {\n    prop targetMode { link -arg m: any; m = TargetMode.VM; }\n    prop disableGC { link -arg v: bool; v = false; }\n    prop checkInfiniteLoops { link -arg v: bool; v = true; }\n}\n`;
            await vscode.workspace.fs.writeFile(propsUri, Buffer.from(content, 'utf8'));
            const doc = await vscode.workspace.openTextDocument(propsUri);
            await vscode.window.showTextDocument(doc);
            updateStatusBar();
        }),
        vscode.commands.registerCommand('kinet.enableIconTheme', async () => {
            await vscode.workspace.getConfiguration('workbench').update('iconTheme', 'kinet-icons', vscode.ConfigurationTarget.Global);
            vscode.window.showInformationMessage('Kinet File Icons theme enabled.');
        })
    );

    const legend = new vscode.SemanticTokensLegend(SEMANTIC_TOKEN_TYPES, SEMANTIC_TOKEN_MODIFIERS);
    const semanticProvider = vscode.languages.registerDocumentSemanticTokensProvider(
        ['kinet', 'kinet-props'],
        {
            provideDocumentSemanticTokens(document) {
                const builder = new vscode.SemanticTokensBuilder(legend);
                const tokens = computeSemanticTokens(document.getText(), symbolIndex);
                for (const tk of tokens) {
                    builder.push(tk.line, tk.col, tk.len, tk.type, tk.mods);
                }
                return builder.build();
            }
        },
        legend
    );

    const completionProvider = vscode.languages.registerCompletionItemProvider(
        ['kinet', 'kinet-props'],
        {
            provideCompletionItems(document, position) {
                const items = [];
                const lineText = document.lineAt(position).text.slice(0, position.character);
                const fullText = document.getText();
                const isPropsFile = path.basename(document.uri.fsPath) === 'props.kn';
                const ctx = extractContextSymbols(fullText, position.line + 1, document.uri.fsPath);
                const liveAndIndexedTypes = [...ctx.parsed.types, ...symbolIndex];

                // 1) `import ...` completion
                if (/^\s*import\s+[A-Za-z0-9_.*]*$/.test(lineText)) {
                    const seenNs = new Set();
                    for (const sym of liveAndIndexedTypes) {
                        if (sym.namespace && !seenNs.has(sym.namespace)) {
                            seenNs.add(sym.namespace);
                            const wc = new vscode.CompletionItem(`${sym.namespace}.*;`, vscode.CompletionItemKind.Module);
                            wc.detail = `Import all types from ${sym.namespace}`;
                            items.push(wc);
                        }
                        if (sym.namespace) {
                            const ex = new vscode.CompletionItem(`${sym.fqn};`, vscode.CompletionItemKind.Class);
                            ex.detail = `Import ${sym.fqn}`;
                            items.push(ex);
                        }
                    }
                    return items;
                }

                // 2) `namespace ...` completion
                if (/^\s*namespace\s+[A-Za-z0-9_.]*$/.test(lineText)) {
                    const { root } = resolveCompilerAndStdlib();
                    if (root) {
                        const relDir = path.relative(root, path.dirname(document.uri.fsPath));
                        if (relDir && !relDir.startsWith('..')) {
                            const guessed = relDir.split(path.sep).filter(Boolean).join('.');
                            if (guessed) {
                                const item = new vscode.CompletionItem(`${guessed};`, vscode.CompletionItemKind.Module);
                                item.detail = 'Suggested namespace from directory path';
                                items.push(item);
                            }
                        }
                    }
                    const seenNs = new Set();
                    for (const sym of symbolIndex) {
                        if (sym.namespace && !seenNs.has(sym.namespace)) {
                            seenNs.add(sym.namespace);
                            items.push(new vscode.CompletionItem(`${sym.namespace};`, vscode.CompletionItemKind.Module));
                        }
                    }
                    return items;
                }

                // 3) Mark completion after `*`
                if (/\*[a-z0-9-]*$/.test(lineText)) {
                    const seenMarks = new Set();
                    for (const mk of BUILTIN_MARKS) {
                        seenMarks.add(mk.name);
                        const item = new vscode.CompletionItem(`*${mk.name}`, vscode.CompletionItemKind.Property);
                        item.insertText = mk.name;
                        item.detail = 'Kinet built-in mark';
                        item.documentation = mk.detail;
                        items.push(item);
                    }
                    for (const sym of liveAndIndexedTypes) {
                        if (sym.kind === 'mark') {
                            const kebab = sym.name.replace(/([a-z0-9])([A-Z])/g, '$1-$2').toLowerCase();
                            if (seenMarks.has(kebab)) continue;
                            seenMarks.add(kebab);
                            const item = new vscode.CompletionItem(`*${kebab}`, vscode.CompletionItemKind.Property);
                            item.insertText = kebab;
                            item.detail = `${sym.fqn} (mark)`;
                            items.push(item);
                        }
                    }
                    return items;
                }

                // 4) Member completion after `receiver.`
                const dotMatch = /([A-Za-z_][A-Za-z0-9_]*)\.[A-Za-z0-9_]*$/.exec(lineText);
                if (dotMatch) {
                    const recv = dotMatch[1];
                    if (isPropsFile && recv === 'TargetMode') {
                        for (const m of ['VM', 'JIT', 'AOT']) {
                            items.push(new vscode.CompletionItem(m, vscode.CompletionItemKind.EnumMember));
                        }
                        return items;
                    }
                    let rawType = recv;
                    if (recv === 'this' && ctx.enclosingType) {
                        rawType = ctx.enclosingType.name;
                    } else if (ctx.params.has(recv)) {
                        rawType = ctx.params.get(recv).type;
                    } else if (ctx.locals.has(recv)) {
                        rawType = ctx.locals.get(recv).type;
                    } else if (ctx.enclosingType) {
                        const fld = ctx.enclosingType.fields.find(f => f.name === recv);
                        if (fld) rawType = fld.type;
                    }

                    const isExceptional = rawType.endsWith('~') || rawType.startsWith('Exceptional<') || rawType === 'Exceptional';
                    let innerRaw = rawType;
                    if (rawType.endsWith('~')) innerRaw = rawType.slice(0, -1);
                    else if (rawType.startsWith('Exceptional<') && rawType.endsWith('>')) innerRaw = rawType.slice(12, -1);

                    const seenMembers = new Set();
                    if (isExceptional) {
                        for (const [mName, retT] of [['hasException', 'bool'], ['exception', 'Exception?'], ['suppress', 'none']]) {
                            seenMembers.add(`m:${mName}:0`);
                            const item = new vscode.CompletionItem(mName, vscode.CompletionItemKind.Method);
                            item.detail = `${mName}() -> ${retT} (Exceptional)`;
                            item.sortText = `0_${mName}`;
                            items.push(item);
                        }
                    }

                    const cleanInner = innerRaw.replace(/<.*>$|[?~]$/g, '').trim();
                    if (cleanInner.endsWith('[]')) {
                        const lenItem = new vscode.CompletionItem('len', vscode.CompletionItemKind.Property);
                        lenItem.detail = 'len: int';
                        items.push(lenItem);
                    } else if (cleanInner === 'string') {
                        const strMembers = [
                            ['len', 'int', 0, ''],
                            ['charAt', 'string', 1, 'index'],
                            ['charCodeAt', 'int', 1, 'index'],
                            ['substring', 'string', 1, 'start'],
                            ['indexOf', 'int', 1, 'needle'],
                            ['startsWith', 'bool', 1, 'prefix'],
                            ['endsWith', 'bool', 1, 'suffix'],
                            ['trim', 'string', 0, ''],
                            ['equals', 'bool', 1, 'other'],
                            ['hashCode', 'long', 0, '']
                        ];
                        for (const [mName, retT, argc, argName] of strMembers) {
                            seenMembers.add(`m:${mName}:${argc}`);
                            const item = new vscode.CompletionItem(mName, argc === 0 && mName === 'len' ? vscode.CompletionItemKind.Property : vscode.CompletionItemKind.Method);
                            item.detail = `${mName} -> ${retT}`;
                            if (argc > 0) item.insertText = new vscode.SnippetString(`${mName} <- \${1:${argName}};`);
                            items.push(item);
                        }
                    }

                    const targetTypeName = cleanInner.replace(/\[\]$/, '');
                    const matchedTypes = liveAndIndexedTypes.filter(s => s.name === targetTypeName);
                    for (const sym of matchedTypes) {
                        for (const f of sym.fields) {
                            if (seenMembers.has(`f:${f.name}`)) continue;
                            seenMembers.add(`f:${f.name}`);
                            const item = new vscode.CompletionItem(f.name, vscode.CompletionItemKind.Field);
                            item.detail = `${f.name}: ${f.type}`;
                            items.push(item);
                        }
                        for (const m of sym.methods) {
                            if (m.name === 'constructor' || m.name === 'destructor') continue;
                            const sigKey = `m:${m.name}:${m.params.length}`;
                            if (seenMembers.has(sigKey)) continue;
                            seenMembers.add(sigKey);
                            const item = new vscode.CompletionItem(m.name, vscode.CompletionItemKind.Method);
                            const sigArgs = m.params.map(p => `${p.name}: ${p.type}`).join(', ');
                            item.detail = `${m.phase ? `@${m.phase} ` : ''}${m.name}(${sigArgs}) -> ${m.returnType}`;
                            item.insertText = m.params.length > 0
                                ? new vscode.SnippetString(`${m.name} <- \${1:${m.params[0].name}};`)
                                : m.name;
                            items.push(item);
                        }
                    }
                    // Also include universal equals/hashCode for non-array primitives/classes
                    if (!cleanInner.endsWith('[]') && targetTypeName !== 'string') {
                        for (const [mName, retT, argc, argName] of [['equals', 'bool', 1, 'other'], ['hashCode', 'long', 0, '']]) {
                            if (!seenMembers.has(`m:${mName}:${argc}`)) {
                                const item = new vscode.CompletionItem(mName, vscode.CompletionItemKind.Method);
                                item.detail = `${mName} -> ${retT}`;
                                if (argc > 0) item.insertText = new vscode.SnippetString(`${mName} <- \${1:${argName}};`);
                                items.push(item);
                            }
                        }
                    }
                    return items;
                }

                // 5) props.kn keys
                if (isPropsFile) {
                    for (const pk of PROPS_KEYS) {
                        const item = new vscode.CompletionItem(pk.name, vscode.CompletionItemKind.Property);
                        item.detail = pk.detail;
                        item.insertText = new vscode.SnippetString(pk.insert);
                        items.push(item);
                    }
                    return items;
                }

                // 6) Local variables, -arg parameters, and enclosing class fields & methods
                for (const [, p] of ctx.params) {
                    const item = new vscode.CompletionItem(p.name, vscode.CompletionItemKind.Variable);
                    item.detail = `-arg ${p.name}: ${p.type}`;
                    item.sortText = `0_${p.name}`;
                    items.push(item);
                }
                for (const [, lv] of ctx.locals) {
                    const item = new vscode.CompletionItem(lv.name, vscode.CompletionItemKind.Variable);
                    item.detail = `local ${lv.name}: ${lv.type}${lv.isLock ? ' (lock)' : ''}`;
                    item.sortText = `0_${lv.name}`;
                    items.push(item);
                }
                if (ctx.enclosingType) {
                    for (const f of ctx.enclosingType.fields) {
                        const item = new vscode.CompletionItem(f.name, vscode.CompletionItemKind.Field);
                        item.detail = `field ${f.name}: ${f.type}`;
                        item.sortText = `1_${f.name}`;
                        items.push(item);
                    }
                    for (const m of ctx.enclosingType.methods) {
                        if (m.name === 'constructor' || m.name === 'destructor' || m.name === 'main') continue;
                        const item = new vscode.CompletionItem(m.name, vscode.CompletionItemKind.Method);
                        const sigArgs = m.params.map(p => `${p.name}: ${p.type}`).join(', ');
                        item.detail = `${m.phase ? `@${m.phase} ` : ''}${m.name}(${sigArgs}) -> ${m.returnType}`;
                        item.sortText = `1_${m.name}`;
                        item.insertText = m.params.length > 0
                            ? new vscode.SnippetString(`${m.name} <- \${1:${m.params[0].name}};`)
                            : m.name;
                        items.push(item);
                    }
                }

                // 7) Keywords & primitives
                for (const kw of KINET_KEYWORDS) {
                    const item = new vscode.CompletionItem(kw, vscode.CompletionItemKind.Keyword);
                    item.sortText = `2_${kw}`;
                    items.push(item);
                }
                for (const pr of KINET_PRIMITIVES) {
                    const item = new vscode.CompletionItem(pr, vscode.CompletionItemKind.TypeParameter);
                    item.sortText = `2_${pr}`;
                    items.push(item);
                }

                // 8) Types with auto-import
                const cfg = vscode.workspace.getConfiguration('kinet');
                const importStyle = cfg.get('autoImportStyle', 'explicit');
                const seenNames = new Set();
                for (const sym of liveAndIndexedTypes) {
                    if (seenNames.has(sym.fqn)) continue;
                    seenNames.add(sym.fqn);
                    const kind = sym.kind === 'enum' ? vscode.CompletionItemKind.Enum
                               : (sym.kind === 'contract' || sym.kind === 'lambda-contract') ? vscode.CompletionItemKind.Interface
                               : vscode.CompletionItemKind.Class;
                    const item = new vscode.CompletionItem(sym.name, kind);
                    item.detail = `${sym.fqn}${sym.color ? ` (${sym.color})` : ''}`;
                    item.sortText = `3_${sym.name}`;
                    if (!ctx.parsed.types.some(lt => lt.name === sym.name)) {
                        const edit = computeAutoImportEdit(fullText, sym, importStyle);
                        if (edit) {
                            item.additionalTextEdits = [
                                vscode.TextEdit.insert(new vscode.Position(edit.line, 0), edit.text)
                            ];
                        }
                    }
                    items.push(item);
                }
                return items;
            }
        },
        '.', '*', '@', ' '
    );

    const hoverProvider = vscode.languages.registerHoverProvider(['kinet', 'kinet-props'], {
        provideHover(document, position) {
            const range = document.getWordRangeAtPosition(position, /\*?[A-Za-z_][A-Za-z0-9_-]*/);
            if (!range) return null;
            const word = document.getText(range);

            if (word.startsWith('*')) {
                const name = word.slice(1);
                const mk = BUILTIN_MARKS.find(m => m.name === name);
                if (mk) {
                    return new vscode.Hover(new vscode.MarkdownString(`**\`*${mk.name}\`** — ${mk.detail}`));
                }
            }

            const pk = PROPS_KEYS.find(p => p.name === word);
            if (pk && path.basename(document.uri.fsPath) === 'props.kn') {
                return new vscode.Hover(new vscode.MarkdownString(`**\`${pk.name}\`**: \`${pk.detail}\``));
            }

            const ctx = extractContextSymbols(document.getText(), position.line + 1, document.uri.fsPath);
            if (ctx.params.has(word)) {
                const p = ctx.params.get(word);
                return new vscode.Hover(new vscode.MarkdownString(`\`\`\`kinet\n-arg ${p.name}: ${p.type}\n\`\`\``));
            }
            if (ctx.locals.has(word)) {
                const lv = ctx.locals.get(word);
                return new vscode.Hover(new vscode.MarkdownString(`\`\`\`kinet\n${lv.isLock ? 'lock ' : ''}${lv.name}: ${lv.type}\n\`\`\``));
            }
            if (ctx.enclosingType) {
                const f = ctx.enclosingType.fields.find(fld => fld.name === word);
                if (f) {
                    return new vscode.Hover(new vscode.MarkdownString(`\`\`\`kinet\nfield ${f.name}: ${f.type}\n\`\`\``));
                }
            }

            const allTypes = [...ctx.parsed.types, ...symbolIndex];
            if (sym) {
                const md = new vscode.MarkdownString();
                const hdr = `${sym.isNoGc ? '*no-gc ' : ''}${sym.color ? sym.color + ' ' : ''}${sym.kind} ${sym.fqn}${sym.genericParams ? `<${sym.genericParams}>` : ''}`;
                md.appendCodeblock(hdr, 'kinet');
                if (sym.doc) md.appendMarkdown(`${sym.doc}\n\n`);
                md.appendMarkdown(`Defined in \`${path.basename(sym.filePath)}:${sym.line}\``);
                return new vscode.Hover(md);
            }
            return null;
        }
    });

    const defProvider = vscode.languages.registerDefinitionProvider(['kinet', 'kinet-props'], {
        provideDefinition(document, position) {
            const range = document.getWordRangeAtPosition(position, /[A-Za-z_][A-Za-z0-9_]*/);
            if (!range) return null;
            const word = document.getText(range);
            const fullText = document.getText();
            const ctx = extractContextSymbols(fullText, position.line + 1, document.uri.fsPath);
            const allTypes = [...ctx.parsed.types, ...symbolIndex];

            // Check `receiver.member` (Ctrl+Click on method or field of another class)
            const beforeWord = document.lineAt(position.line).text.slice(0, range.start.character);
            const recvMatch = /([A-Za-z_][A-Za-z0-9_]*)\.\s*$/.exec(beforeWord);
            if (recvMatch) {
                const recv = recvMatch[1];
                let rawType = recv;
                if (recv === 'this' && ctx.enclosingType) rawType = ctx.enclosingType.name;
                else if (ctx.params.has(recv)) rawType = ctx.params.get(recv).type;
                else if (ctx.locals.has(recv)) rawType = ctx.locals.get(recv).type;
                else if (ctx.enclosingType) {
                    const fld = ctx.enclosingType.fields.find(f => f.name === recv);
                    if (fld) rawType = fld.type;
                }
                let innerRaw = rawType;
                if (rawType.endsWith('~')) innerRaw = rawType.slice(0, -1);
                else if (rawType.startsWith('Exceptional<') && rawType.endsWith('>')) innerRaw = rawType.slice(12, -1);
                const targetTypeName = innerRaw.replace(/<.*>$|\[\]$|[?~]$/g, '').trim();

                for (const sym of allTypes) {
                    if (sym.name !== targetTypeName) continue;
                    const m = sym.methods.find(mtd => mtd.name === word);
                    if (m) return new vscode.Location(vscode.Uri.file(sym.filePath), new vscode.Position(Math.max(0, m.line - 1), 0));
                    const f = sym.fields.find(fld => fld.name === word);
                    if (f) return new vscode.Location(vscode.Uri.file(sym.filePath), new vscode.Position(Math.max(0, f.line - 1), 0));
                }
            }

            if (ctx.params.has(word)) {
                return new vscode.Location(document.uri, new vscode.Position(ctx.params.get(word).line - 1, 0));
            }
            if (ctx.locals.has(word)) {
                return new vscode.Location(document.uri, new vscode.Position(ctx.locals.get(word).line - 1, 0));
            }
            if (ctx.enclosingType) {
                const f = ctx.enclosingType.fields.find(fld => fld.name === word);
                if (f) return new vscode.Location(document.uri, new vscode.Position(f.line - 1, 0));
                const m = ctx.enclosingType.methods.find(mtd => mtd.name === word);
                if (m) return new vscode.Location(document.uri, new vscode.Position(m.line - 1, 0));
            }
            const sym = allTypes.find(s => s.name === word);
            if (sym) {
                return new vscode.Location(vscode.Uri.file(sym.filePath), new vscode.Position(Math.max(0, sym.line - 1), 0));
            }
            for (const s of allTypes) {
                const m = s.methods.find(mtd => mtd.name === word);
                if (m) return new vscode.Location(vscode.Uri.file(s.filePath), new vscode.Position(Math.max(0, m.line - 1), 0));
            }
            return null;
        }
    });

    context.subscriptions.push(
        semanticProvider,
        completionProvider,
        hoverProvider,
        defProvider,
        vscode.window.onDidChangeActiveTextEditor(ed => {
            updateStatusBar();
            if (ed) {
                maybePromptMissingToolchain(ed.document);
                runCheckOnDocument(ed.document, true);
            }
        }),
        vscode.workspace.onDidSaveTextDocument(doc => {
            if (isKinetDoc(doc)) {
                rebuildIndex();
                runCheckOnDocument(doc, false);
            }
        }),
        vscode.workspace.onDidChangeTextDocument(ev => {
            if (isKinetDoc(ev.document)) {
                scheduleCheck(ev.document);
            }
        })
    );

    rebuildIndex();
    if (vscode.window.activeTextEditor) {
        maybePromptMissingToolchain(vscode.window.activeTextEditor.document);
        runCheckOnDocument(vscode.window.activeTextEditor.document, true);
    }

    const currentIconTheme = vscode.workspace.getConfiguration('workbench').get('iconTheme');
    if (currentIconTheme !== 'kinet-icons' && !context.globalState.get('kinet.iconThemePrompted', false)) {
        context.globalState.update('kinet.iconThemePrompted', true);
        vscode.window.showInformationMessage(
            'Enable "Kinet File Icons" to display custom kinet-start icons on entry-point .kn files?',
            'Enable'
        ).then(choice => {
            if (choice === 'Enable') {
                vscode.workspace.getConfiguration('workbench').update('iconTheme', 'kinet-icons', vscode.ConfigurationTarget.Global);
            }
        });
    }
}

function deactivate() {}

module.exports = {
    activate,
    deactivate,
    parseDiagnosticsOutput,
    parseKnSource,
    extractContextSymbols,
    computeSemanticTokens,
    indexDirectory,
    computeAutoImportEdit
};
