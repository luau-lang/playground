import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import createLuauModule from './luau-module.js';
import type { ExecuteResult, LuauWasmModule } from './types.ts';

// Run the actual playground WASM in Node without a browser fetch.
const wasm = new WebAssembly.Module(readFileSync(new URL('../../../public/wasm/luau.wasm', import.meta.url)));

const module = await createLuauModule({
  instantiateWasm(imports: WebAssembly.Imports, receiveInstance: (instance: WebAssembly.Instance, module: WebAssembly.Module) => void) {
    const instance = new WebAssembly.Instance(wasm, imports);
    receiveInstance(instance, wasm);
    return instance.exports;
  },
}) as LuauWasmModule;

function execute(files: Record<string, string>, code: string): ExecuteResult {
  module.ccall('luau_clear_modules', null, [], []);
  for (const [name, source] of Object.entries(files)) {
    module.ccall('luau_add_module', null, ['string', 'string'], [name, source]);
  }
  return JSON.parse(module.ccall('luau_execute', 'string', ['string'], [code]));
}

test('mutually requiring modules report a cycle instead of recursing', () => {
  const result = execute({
    'a.luau': 'return require("./b")',
    'b.luau': 'return require("./a")',
  }, 'print(require("./a"))');

  assert.equal(result.success, false);
  assert.match(result.error ?? '', /cyclic require of module 'a\.luau'/);
  assert.equal((result.error?.match(/error running module/g) ?? []).length, 2);
});

test('self-require also detects a cycle when the extension is omitted', () => {
  const result = execute({
    'a.luau': 'return require("./a.luau")',
  }, 'print(require("./a"))');

  assert.equal(result.success, false);
  assert.match(result.error ?? '', /cyclic require of module 'a\.luau'/);
  assert.equal((result.error?.match(/error running module/g) ?? []).length, 1);
});

test('shared dependencies and repeated requires still use the cached value', () => {
  const result = execute({
    'a.luau': 'return require("./leaf")',
    'b.luau': 'return require("./leaf.luau")',
    'leaf.luau': 'print("loaded"); return {}',
  }, 'print(require("./a") == require("./b"), require("./a") == require("./a.luau"))');

  assert.equal(result.success, true);
  assert.equal(result.output, 'loaded\ntrue\ttrue');
});

test('failed module loads do not leave a stale cycle marker', () => {
  const result = execute({
    'bad.luau': 'error("expected failure")',
    'good.luau': 'return 42',
  }, `
local ok, err = pcall(require, "./bad")
assert(not ok and string.find(err, "expected failure", 1, true))
local okAgain, errAgain = pcall(require, "./bad.luau")
assert(not okAgain and string.find(errAgain, "expected failure", 1, true))
print(require("./good"))
`);

  assert.equal(result.success, true, result.error);
  assert.equal(result.output, '42');
});

test('a module can catch a cycle and finish loading', () => {
  const result = execute({
    'a.luau': `
local ok, err = pcall(require, "./a")
assert(not ok and string.find(err, "cyclic require", 1, true))
return 7
`,
  }, 'print(require("./a"), require("./a.luau"))');

  assert.equal(result.success, true, result.error);
  assert.equal(result.output, '7\t7');
});
