const { DebugAdapterExecutable, Position, Range, Uri, commands, debug, workspace, window } = require('vscode');
const { existsSync } = require('node:fs');
const { open } = require('node:fs/promises');
const { basename, dirname, join, resolve } = require('node:path');
const { LanguageClient } = require('vscode-languageclient/node');
const { registerTesting } = require('./testing.cjs');

let client;

async function windowsDebugSymbols(program) {
    const image = await open(program, 'r');
    try {
        async function read(offset, size) {
            const bytes = Buffer.alloc(size);
            const { bytesRead } = await image.read(bytes, 0, size, offset);
            if (bytesRead !== size) throw new Error('Incomplete PE debug information');
            return bytes;
        }

        const dos = await read(0, 64);
        if (dos.toString('ascii', 0, 2) !== 'MZ') return;
        const peOffset = dos.readUInt32LE(60);
        const coff = await read(peOffset, 24);
        if (coff.readUInt32LE(0) !== 0x4550) return;
        const optional = await read(peOffset + coff.length, coff.readUInt16LE(20));
        // The PE32+ debug directory is data-directory entry 6.
        if (optional.length < 168 || optional.readUInt16LE(0) !== 0x20b || optional.readUInt32LE(108) <= 6) return;
        const debugAddress = optional.readUInt32LE(160);
        const debugSize = optional.readUInt32LE(164);
        const entrySize = 28;
        if (debugSize < entrySize || debugSize % entrySize !== 0) return;

        const sections = await read(peOffset + coff.length + optional.length, coff.readUInt16LE(6) * 40);
        for (let section = 0; section < sections.length; section += 40) {
            const offset = debugAddress - sections.readUInt32LE(section + 12);
            if (offset < 0 || offset + debugSize > sections.readUInt32LE(section + 16)) continue;
            const directory = sections.readUInt32LE(section + 20) + offset;
            for (let index = 0; index < debugSize; index += entrySize) {
                const entry = await read(directory + index, entrySize);
                const size = entry.readUInt32LE(16);
                if (entry.readUInt32LE(12) !== 2 || size <= 24) continue;
                // An RSDS record stores the matching PDB basename after its GUID and age.
                const codeView = await read(entry.readUInt32LE(24), Math.min(size, 24 + 255 * 4 + 1));
                const end = codeView.indexOf(0, 24);
                if (codeView.toString('ascii', 0, 4) !== 'RSDS' || end < 25) continue;
                const name = codeView.toString('utf8', 24, end);
                if (name === basename(name) && name.toLowerCase().endsWith('.pdb') && !name.includes(':'))
                    return join(dirname(program), name);
            }
            return;
        }
    } finally {
        await image.close();
    }
}

function registerDebugging(context) {
    context.subscriptions.push(debug.registerDebugConfigurationProvider('lyra', {
        resolveDebugConfiguration(folder, configuration) {
            let program = configuration.program;
            if (!program && folder) {
                const executable = process.platform === 'win32' ? 'app.exe' : 'app';
                program = join(folder.uri.fsPath, 'build', 'debug', executable);
            }
            if (!program) {
                void window.showErrorMessage('Set a Lyra executable in the launch configuration.');
                return undefined;
            }
            configuration.program = program;
            configuration.cwd ??= folder?.uri.fsPath;
            return configuration;
        },
        async resolveDebugConfigurationWithSubstitutedVariables(folder, configuration) {
            if (process.platform !== 'win32') return configuration;
            let program = resolve(folder?.uri.fsPath ?? process.cwd(), configuration.cwd ?? '.', configuration.program);
            if (!existsSync(program) && existsSync(program + '.exe')) program += '.exe';
            configuration.program = program;
            const symbols = await windowsDebugSymbols(program).catch(() => undefined);
            if (symbols && existsSync(symbols)) {
                const command = `target symbols add "${symbols.replaceAll('\\', '/').replaceAll('"', '\\"')}"`;
                const commands = Array.isArray(configuration.preRunCommands) ? configuration.preRunCommands : [];
                configuration.preRunCommands = [...commands, command];
            }
            return configuration;
        },
    }));
    context.subscriptions.push(debug.registerDebugAdapterDescriptorFactory('lyra', {
        createDebugAdapterDescriptor(session) {
            const configured = workspace.getConfiguration('lyra').get('debugAdapterPath');
            const command = configured || process.env.LYRA_LLDB_DAP || 'lldb-dap';
            return new DebugAdapterExecutable(command, [], {
                cwd: session.workspaceFolder?.uri.fsPath,
                windowsHide: true,
            });
        },
    }));
}

function registerAnalysis(context, configuration) {
    const dimmed = window.createTextEditorDecorationType({ opacity: '0.5' });
    const pending = new WeakMap();
    let timer;
    let disposed = false;
    let revision = 0;
    async function decorate(editor) {
        const document = editor.document;
        if (document.languageId !== 'lyra' || document.uri.scheme !== 'file') return;
        const request = { version: document.version, revision };
        pending.set(editor, request);
        try {
            const ranges = await client.sendRequest('textDocument/lyraInactiveRanges', { textDocument: { uri: document.uri.toString() } });
            if (disposed || pending.get(editor) !== request || document.version !== request.version || revision !== request.revision) return;
            editor.setDecorations(dimmed, (ranges || []).map(({ start, end }) => new Range(start.line, start.character, end.line, end.character)));
        } catch {
            if (!disposed && pending.get(editor) === request) editor.setDecorations(dimmed, []);
        }
    }
    function refresh() {
        if (disposed) return;
        clearTimeout(timer);
        timer = setTimeout(() => window.visibleTextEditors.forEach(editor => void decorate(editor)), 100);
    }
    context.subscriptions.push(dimmed, window.onDidChangeVisibleTextEditors(refresh), workspace.onDidChangeTextDocument(refresh),
        workspace.onDidChangeConfiguration(async event => {
            if (!event.affectsConfiguration('lyra.analysis')) return;
            revision++;
            window.visibleTextEditors.forEach(editor => editor.setDecorations(dimmed, []));
            await client.sendNotification('workspace/didChangeConfiguration', { settings: { lyra: { analysis: configuration() } } });
            if (!disposed) refresh();
        }), { dispose() { disposed = true; clearTimeout(timer); } });
    refresh();
    return refresh;
}

async function activate(context) {
    const command = workspace.getConfiguration('lyra').get('serverPath');
    const analysis = () => workspace.getConfiguration('lyra').get('analysis');
    registerTesting(context, command, analysis);
    registerDebugging(context);
    let refreshAnalysis;
    client = new LanguageClient('lyra', 'Lyra Language Server', {
        command,
        args: ['lsp', '--stdio'],
        options: { cwd: __dirname, shell: false, windowsHide: true },
    }, {
        documentSelector: [{ scheme: 'file', language: 'lyra' }, { scheme: 'file', pattern: '**/lyra.json' }],
        initializationOptions: { analysis: analysis() },
        middleware: {
            handleDiagnostics(uri, diagnostics, next) {
                next(uri, diagnostics);
                refreshAnalysis?.();
            },
        },
    });
    await client.start();
    refreshAnalysis = registerAnalysis(context, analysis);
    context.subscriptions.push(commands.registerCommand('lyra.showGenerationOrigin', async () => {
        const editor = window.activeTextEditor;
        if (editor?.document.languageId !== 'lyra') return;
        const { line, character } = editor.selection.active;
        const origin = await client.sendRequest('textDocument/lyraGenerationOrigin', {
            textDocument: { uri: editor.document.uri.toString() },
            position: { line, character },
        });
        if (!origin) {
            await window.showInformationMessage('The current selection has no recorded Lyra generator.');
            return;
        }
        const inputs = [];
        if (origin.location) {
            inputs.push({
                label: `${origin.location.path}:${origin.location.line}`,
                description: 'Mapped input',
                target: origin.location.uri,
                line: origin.location.line - 1,
            });
        }
        for (const input of origin.inputs) {
            inputs.push({ label: input.path, detail: input.sha256, description: input.uri ? 'Input' : 'Input omitted from package', target: input.uri });
        }
        if (!inputs.length) {
            await window.showInformationMessage(`${origin.task} · ${origin.tool} · ${origin.sha256}`);
            return;
        }
        const selected = await window.showQuickPick(inputs, {
            title: `${origin.task} · ${origin.tool} · ${origin.platform}`,
            placeHolder: origin.sha256,
            matchOnDetail: true,
        });
        if (!selected?.target) return;
        const target = Uri.parse(selected.target);
        if (selected.line === undefined) {
            await commands.executeCommand('vscode.open', target);
        } else {
            const position = new Position(selected.line, 0);
            await window.showTextDocument(target, { selection: new Range(position, position) });
        }
    }));
}

async function deactivate() {
    await client?.dispose();
}

module.exports = { activate, deactivate };
