// Rozszerzenie VS Code dla języka Axiom: klient serwera języka (axiom lsp) bez zależności npm,
// polecenia uruchamiania, testów i formatowania, debugger (axiom dap).
'use strict';
const vscode = require('vscode');
const cp = require('child_process');
const path = require('path');
const fs = require('fs');

let server = null;
let nextId = 1;
const pending = new Map();
let buffer = Buffer.alloc(0);
let diagnostics = null;
let output = null;

function axiomPath() {
    const cfg = vscode.workspace.getConfiguration('axiom').get('path');
    if (cfg) return cfg;
    for (const f of vscode.workspace.workspaceFolders || []) {
        for (const rel of ['bin/axiom.exe', 'bin/axiom']) {
            const p = path.join(f.uri.fsPath, rel);
            if (fs.existsSync(p)) return p;
        }
    }
    try {   // zapisana przez tools/install-vscode.ps1
        const p = fs.readFileSync(path.join(__dirname, 'interpreter.txt'), 'utf8').trim();
        if (p && fs.existsSync(p)) return p;
    } catch (e) { /* brak pliku: axiom z PATH */ }
    return process.platform === 'win32' ? 'axiom.exe' : 'axiom';
}

function send(msg) {
    if (!server) return;
    const body = Buffer.from(JSON.stringify(msg), 'utf8');
    server.stdin.write(`Content-Length: ${body.length}\r\n\r\n`);
    server.stdin.write(body);
}

function request(method, params) {
    if (!server) return Promise.resolve(null);
    const id = nextId++;
    send({ jsonrpc: '2.0', id, method, params });
    return new Promise((resolve) => pending.set(id, resolve));
}

function notify(method, params) { send({ jsonrpc: '2.0', method, params }); }

function onData(chunk) {
    buffer = Buffer.concat([buffer, chunk]);
    for (;;) {
        const sep = buffer.indexOf('\r\n\r\n');
        if (sep < 0) return;
        const header = buffer.slice(0, sep).toString('ascii');
        const m = /Content-Length:\s*(\d+)/i.exec(header);
        const len = m ? parseInt(m[1], 10) : 0;
        if (buffer.length < sep + 4 + len) return;
        const body = buffer.slice(sep + 4, sep + 4 + len).toString('utf8');
        buffer = buffer.slice(sep + 4 + len);
        let msg;
        try { msg = JSON.parse(body); } catch (e) { continue; }
        if (msg.id !== undefined && pending.has(msg.id)) {
            pending.get(msg.id)(msg.result);
            pending.delete(msg.id);
        } else if (msg.method === 'textDocument/publishDiagnostics') {
            const uri = vscode.Uri.parse(msg.params.uri);
            diagnostics.set(uri, msg.params.diagnostics.map((d) => {
                const diag = new vscode.Diagnostic(toRange(d.range), d.message, d.severity === 1 ? vscode.DiagnosticSeverity.Error : vscode.DiagnosticSeverity.Warning);
                diag.source = 'axiom';
                return diag;
            }));
        }
    }
}

const toPos = (p) => new vscode.Position(p.line, p.character);
const toRange = (r) => new vscode.Range(toPos(r.start), toPos(r.end));
const toLoc = (l) => new vscode.Location(vscode.Uri.parse(l.uri), toRange(l.range));
const docParams = (doc, pos) => ({ textDocument: { uri: doc.uri.toString() }, position: { line: pos.line, character: pos.character } });

function startServer(context) {
    const exe = axiomPath();
    try {
        server = cp.spawn(exe, ['lsp'], { cwd: (vscode.workspace.workspaceFolders || [])[0]?.uri.fsPath });
    } catch (e) {
        vscode.window.showWarningMessage(`Axiom: cannot start the language server (${exe}): ${e.message}`);
        return;
    }
    server.on('error', (e) => {
        output.appendLine(`axiom lsp: ${e.message}`);
        server = null;
    });
    server.on('exit', () => { server = null; });
    server.stdout.on('data', onData);
    server.stderr.on('data', (d) => output.append(d.toString()));
    const root = (vscode.workspace.workspaceFolders || [])[0];
    request('initialize', { processId: process.pid, rootUri: root ? root.uri.toString() : null, capabilities: {} }).then(() => {
        notify('initialized', {});
        for (const doc of vscode.workspace.textDocuments) openDoc(doc);
    });
}

function openDoc(doc) {
    if (doc.languageId !== 'axiom') return;
    notify('textDocument/didOpen', { textDocument: { uri: doc.uri.toString(), languageId: 'axiom', version: doc.version, text: doc.getText() } });
}

function runInTerminal(args) {
    const exe = axiomPath();
    let term = vscode.window.terminals.find((t) => t.name === 'Axiom');
    if (!term) term = vscode.window.createTerminal('Axiom');
    term.show();
    const q = (s) => (/\s/.test(s) ? `"${s}"` : s);
    const prefix = process.platform === 'win32' && vscode.env.shell && /powershell|pwsh/i.test(vscode.env.shell) ? '& ' : '';
    term.sendText(prefix + [exe, ...args].map(q).join(' '));
}

function activate(context) {
    output = vscode.window.createOutputChannel('Axiom');
    diagnostics = vscode.languages.createDiagnosticCollection('axiom');
    context.subscriptions.push(diagnostics, output);
    if (vscode.workspace.getConfiguration('axiom').get('languageServer', true)) startServer(context);

    const sel = { language: 'axiom' };
    context.subscriptions.push(
        vscode.workspace.onDidOpenTextDocument(openDoc),
        vscode.workspace.onDidChangeTextDocument((e) => {
            if (e.document.languageId !== 'axiom') return;
            notify('textDocument/didChange', { textDocument: { uri: e.document.uri.toString(), version: e.document.version }, contentChanges: [{ text: e.document.getText() }] });
        }),
        vscode.workspace.onDidCloseTextDocument((doc) => {
            if (doc.languageId === 'axiom') notify('textDocument/didClose', { textDocument: { uri: doc.uri.toString() } });
        }),
        vscode.languages.registerCompletionItemProvider(sel, {
            provideCompletionItems: async (doc, pos) => {
                const items = (await request('textDocument/completion', docParams(doc, pos))) || [];
                return items.map((c) => {
                    const it = new vscode.CompletionItem(c.label, (c.kind || 1) - 1);
                    if (c.detail) it.detail = c.detail;
                    if (c.documentation) it.documentation = new vscode.MarkdownString(c.documentation);
                    return it;
                });
            },
        }, '.'),
        vscode.languages.registerHoverProvider(sel, {
            provideHover: async (doc, pos) => {
                const h = await request('textDocument/hover', docParams(doc, pos));
                return h ? new vscode.Hover(new vscode.MarkdownString(h.contents.value)) : null;
            },
        }),
        vscode.languages.registerDefinitionProvider(sel, {
            provideDefinition: async (doc, pos) => ((await request('textDocument/definition', docParams(doc, pos))) || []).map(toLoc),
        }),
        vscode.languages.registerReferenceProvider(sel, {
            provideReferences: async (doc, pos) => ((await request('textDocument/references', { ...docParams(doc, pos), context: { includeDeclaration: true } })) || []).map(toLoc),
        }),
        vscode.languages.registerRenameProvider(sel, {
            provideRenameEdits: async (doc, pos, newName) => {
                const res = await request('textDocument/rename', { ...docParams(doc, pos), newName });
                const edit = new vscode.WorkspaceEdit();
                if (res && res.changes) for (const uri of Object.keys(res.changes))
                    for (const e of res.changes[uri]) edit.replace(vscode.Uri.parse(uri), toRange(e.range), e.newText);
                return edit;
            },
        }),
        vscode.languages.registerDocumentSymbolProvider(sel, {
            provideDocumentSymbols: async (doc) => ((await request('textDocument/documentSymbol', { textDocument: { uri: doc.uri.toString() } })) || [])
                .map((s) => new vscode.SymbolInformation(s.name, s.kind - 1, s.containerName || '', toLoc(s.location))),
        }),
        vscode.languages.registerWorkspaceSymbolProvider({
            provideWorkspaceSymbols: async (query) => ((await request('workspace/symbol', { query })) || [])
                .map((s) => new vscode.SymbolInformation(s.name, s.kind - 1, s.containerName || '', toLoc(s.location))),
        }),
        vscode.languages.registerDocumentFormattingEditProvider(sel, {
            provideDocumentFormattingEdits: async (doc) => ((await request('textDocument/formatting', { textDocument: { uri: doc.uri.toString() }, options: {} })) || [])
                .map((e) => vscode.TextEdit.replace(new vscode.Range(0, 0, doc.lineCount + 1, 0), e.newText)),
        }),
        vscode.commands.registerCommand('axiom.run', () => {
            const ed = vscode.window.activeTextEditor;
            if (!ed) return;
            ed.document.save().then(() => runInTerminal([ed.document.fileName]));
        }),
        vscode.commands.registerCommand('axiom.test', () => {
            const ed = vscode.window.activeTextEditor;
            runInTerminal(['test', ed && ed.document.languageId === 'axiom' ? ed.document.fileName : '.']);
        }),
        vscode.commands.registerCommand('axiom.repl', () => runInTerminal([])),
        vscode.commands.registerCommand('axiom.restartServer', () => {
            if (server) { try { server.kill(); } catch (e) { /* ignorujemy */ } }
            server = null;
            startServer(context);
        }),
        vscode.debug.registerDebugAdapterDescriptorFactory('axiom', {
            createDebugAdapterDescriptor: () => new vscode.DebugAdapterExecutable(axiomPath(), ['dap']),
        }),
        vscode.debug.registerDebugConfigurationProvider('axiom', {
            resolveDebugConfiguration: (folder, config) => {
                if (!config.type && !config.request && !config.name) {
                    const ed = vscode.window.activeTextEditor;
                    if (ed && ed.document.languageId === 'axiom') {
                        config.type = 'axiom';
                        config.name = 'Axiom: debug current file';
                        config.request = 'launch';
                        config.program = '${file}';
                    }
                }
                if (!config.program) {
                    return vscode.window.showInformationMessage('Axiom: no file to debug').then(() => undefined);
                }
                return config;
            },
        }),
    );
}

function deactivate() {
    if (server) {
        notify('exit', {});
        try { server.kill(); } catch (e) { /* ignorujemy */ }
    }
}

module.exports = { activate, deactivate };
