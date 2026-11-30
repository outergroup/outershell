#!/usr/bin/env python3
"""Check that every implementation of the layout record and endpoint keys agrees."""
import importlib.machinery
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_layout_storage import layout_document, layout_key

ROOT = Path(__file__).resolve().parents[1]
HOST = ['user', 'com.example', 'café:main']
APP = {'frontendID': 'svc:main', 'socketPath': '/run/a "b"/\U0001f33f.sock', 'url': '/lab?x=1&y=/z'}
HOST_KEY = layout_key('host', *HOST)
CONTAINER_KEY = layout_key('container', 'abc', 'svc', *APP.values())
LAYOUT = dict(pins={'root': [], 'user': [HOST_KEY]}, order={'container:abc': [CONTAINER_KEY, 'x']},
              groups=['container:abc', 'user', 'root'],
              names={CONTAINER_KEY: '﻿Lab "\U0001f33f" \\  ', HOST_KEY: 'Notebook'})
LAYOUT['names'] = dict(sorted(LAYOUT['names'].items()))
EXPECTED = layout_document(2 ** 53 - 1, **LAYOUT).hex()
CONTAINER_NAME = LAYOUT['names'][CONTAINER_KEY]


def check(name, output):
    values = json.loads(output)
    assert values == [HOST_KEY, CONTAINER_KEY, EXPECTED, CONTAINER_NAME], (name, values)
    print(f'PASS: {name}')


def test_python():
    path = str(ROOT / 'Resources/outershell-container-provider')
    loader = importlib.machinery.SourceFileLoader('provider', path)
    provider = importlib.util.module_from_spec(importlib.util.spec_from_loader('provider', loader))
    loader.exec_module(provider)
    assert provider.decode_layout_names(bytes.fromhex(EXPECTED)) == LAYOUT['names']
    assert provider.container_endpoint_layout_key({'id': 'ABC'}, dict(APP, serviceID='svc')) == CONTAINER_KEY
    for length in range(len(EXPECTED) // 2):
        try:
            provider.decode_layout_names(bytes.fromhex(EXPECTED)[:length])
        except Exception as error:
            assert type(error).__name__ in ('ValueError', 'error'), error
        else:
            raise AssertionError(length)
    print('PASS: container provider')


def test_javascript(node):
    script = f'''
const fs = require("fs"), vm = require("vm");
const source = fs.readFileSync({json.dumps("Resources/OuterShellWeb/app.js")}, "utf8");
const context = {{TextEncoder, TextDecoder, decoder: new TextDecoder(), Uint8Array, DataView, state: {{}}}};
vm.createContext(context);
vm.runInContext(source.slice(source.indexOf("  function layoutKey("), source.indexOf("  async function fetchLayout(")), context);
const bytes = Uint8Array.from(Buffer.from("{EXPECTED}", "hex"));
for (let length = 0; length < bytes.length; length++) {{
  let failed = false;
  try {{ context.decodeLayout(bytes.slice(0, length).buffer); }} catch {{ failed = true; }}
  if (!failed) throw Error(`accepted ${{length}} bytes`);
}}
const {{layout, revision}} = context.decodeLayout(bytes.buffer);
const app = {json.dumps(APP)}, host = {json.dumps(HOST)};
const container = context.containerBookmarkKey({{id: "abc"}}, {{...app, serviceID: "svc"}});
console.log(JSON.stringify([
  context.hostBookmarkKey({{backend: {{serviceScope: host[0], serviceID: host[1]}}, frontend: {{id: host[2]}}}}), container,
  Buffer.from(context.encodeLayout(layout, revision)).toString("hex"), layout.names[container]]));
'''
    check('web client', subprocess.check_output([*node, '-e', script], cwd=ROOT))


def test_swift(directory):
    main = directory / 'main.swift'
    fields = json.dumps(['host', *HOST]), json.dumps(['container', 'abc', 'svc', *APP.values()])
    main.write_text(f'''
import Foundation
func fields(_ text: String) -> [String] {{ try! JSONDecoder().decode([String].self, from: Data(text.utf8)) }}
let hex = Array("{EXPECTED}")
let data = Data(stride(from: 0, to: hex.count, by: 2).map {{ UInt8(String(hex[$0...$0 + 1]), radix: 16)! }})
for length in 0..<data.count {{
    if (try? OverviewLayout.decode(data.prefix(length))) != nil {{ fatalError("accepted \\(length) bytes") }}
}}
let (layout, revision) = try OverviewLayout.decode(data)
let host = OverviewLayout.key(fields({json.dumps(fields[0])}))
let container = OverviewLayout.key(fields({json.dumps(fields[1])}))
let encoded = layout.encode(revision: revision).map {{ String(format: "%02x", $0) }}.joined()
let output = try JSONEncoder().encode([host, container, encoded, layout.names[container] ?? ""])
FileHandle.standardOutput.write(output)
''')
    subprocess.check_call(['xcrun', 'swiftc', '-o', str(directory / 'swift'), str(main),
                           str(ROOT / 'SharedSwift/OverviewLayout.swift')])
    check('Swift', subprocess.check_output([str(directory / 'swift')]))


def test_c(directory):
    source = directory / 'layout.c'
    literal = lambda data: ''.join(f'\\x{byte:02x}' for byte in data)
    source.write_text(f'''
#include <assert.h>
#include <stdio.h>
#include "Backend/EndpointNames.h"
#include "Backend/OuterShellLayout.h"
int main(void) {{
    static const char data[] = "{literal(bytes.fromhex(EXPECTED))}";
    size_t length = sizeof(data) - 1;
    for (size_t i = 0; i < length; i++) {{
        char *copy = malloc(i ? i : 1);
        memcpy(copy, data, i);
        assert(!layout_document_valid(copy, i));
        free(copy);
    }}
    LayoutNames names;
    StringBuilder key = {{0}};
    assert(layout_names_parse(data, length, &names) && names.count == {len(LAYOUT['names'])});
    assert(endpoint_name_host_layout_key(&key, "{literal(HOST[0].encode())}", "{literal(HOST[1].encode())}", "{literal(HOST[2].encode())}"));
    assert(!strcmp(key.data, "{literal(HOST_KEY.encode())}"));
    assert(!strcmp(layout_names_find(&names, key.data), "Notebook"));
    assert(!strcmp(layout_names_find(&names, "{literal(CONTAINER_KEY.encode())}"), "{literal(CONTAINER_NAME.encode())}"));
    layout_names_free(&names);
    free(key.data);
    return 0;
}}
''')
    subprocess.check_call(['cc', '-std=gnu17', '-Wall', '-Wno-unused-function', '-fsanitize=address,undefined', f'-I{ROOT}',
                           '-o', str(directory / 'c'), str(source), str(ROOT / 'Backend/OuterShellBuffer.c')])
    subprocess.check_call([str(directory / 'c')])
    print('PASS: C')


with tempfile.TemporaryDirectory() as temporary:
    test_python()
    test_c(Path(temporary))
    if shutil.which('xcrun'):
        test_swift(Path(temporary))
    if shutil.which('node'):
        test_javascript(['node'])
    else:
        print('SKIP: web client (node is not installed)')
