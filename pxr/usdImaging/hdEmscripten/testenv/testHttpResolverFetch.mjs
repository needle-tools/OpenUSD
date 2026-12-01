import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {test} from 'node:test';
import vm from 'node:vm';

const source = await readFile(new URL('../httpResolver/resolver.cpp', import.meta.url), 'utf8');
const start = source.indexOf('EM_ASYNC_JS(void, fetch_asset,');
const body = source.slice(source.indexOf('{', start) + 1, source.indexOf('\n});', start));
const workerSetup = await readFile(new URL('../js/AssetUrlResolution.js', import.meta.url), 'utf8');

test('the module modifier and an archive modifier have independent lifetimes', async () => {
	const bytes = new Uint8Array([5, 6, 7]).buffer;
	const Module = {wasmMemory: {}, urlModifier: async url => `${url}?module`};
	vm.runInNewContext(workerSetup, {Module, ENVIRONMENT_IS_PTHREAD: false, ArrayBuffer});
	const load = {operation: 'load', stageUrl: '/stage.usd', exportId: '', method: 'GET'};
	const archive = {...load, operation:'export', exportId:'export-a'};
	const unregister = Module.registerExportUrlModifier('export-a', () => new File([bytes], 'asset.bin'));
	assert.equal(await Module.resolveAssetRequest('/asset.bin', load), '/asset.bin?module');
	assert.deepEqual(await Module.resolveAssetRequest('/asset.bin', archive), bytes);
	unregister();
	assert.equal(await Module.resolveAssetRequest('/asset.bin', archive), '/asset.bin?module');
});

test('a caller-owned Blob URL can be reused by native workers', async () => {
    const bytes = new Uint8Array([5, 6, 7]).buffer;
    const url = URL.createObjectURL(new Blob([bytes]));
    try {
        const Module = {urlModifier: () => url};
        vm.runInNewContext(workerSetup, {Module, ENVIRONMENT_IS_PTHREAD: false, ArrayBuffer, fetch});
        const request = {operation: 'load', stageUrl: '/stage.usd', method: 'GET'};
        assert.deepEqual(await Module.resolveAssetRequest('/asset.bin', request), bytes);
        assert.deepEqual(await Module.resolveAssetRequest('/asset.bin', request), bytes);
    } finally {
        URL.revokeObjectURL(url);
    }
});

async function fetchWithAllocation(pointer, dataPointer = 16, {modifier, hasCachedFile = false} = {}) {
	const writes = [], packet = {}, events = [];
	let networkRequests = 0;
	const bytes = new Uint8Array([1, 2, 3]);
	const context = vm.createContext({
		URL, Uint8Array, Set, console: {warn() {}},
		UTF8ToString: value => value, _malloc: () => pointer,
		GROWABLE_HEAP_I32: () => packet,
		GROWABLE_HEAP_U8: () => ({set: (data, offset) => writes.push({data, offset})}),
		Module: {
			FS_analyzePath: () => ({exists: true, object: {isFolder: false}}),
			FS_readFile: () => bytes,
			onAssetFetchProgress: event => events.push(event),
			resolveAssetRequest: modifier,
		},
		fetch: async () => {networkRequests++; throw new Error('Unexpected network retry');},
	});
	context.ArrayBuffer = ArrayBuffer;
	const fetchAsset = vm.runInContext(`(async function(route, dataPtr, useModifier, stage, job, hasCachedFile) {${body}})`, context);
	await fetchAsset('/asset.usd', dataPointer, Boolean(modifier), '/stage.usd', modifier ? 'export-a' : '', hasCachedFile);
	return {writes, packet, events, networkRequests};
}

test('allocation failure leaves heap bytes intact, reports failure and does not retry a cached asset', async () => {
	const result = await fetchWithAllocation(0);
	assert.deepEqual(result.writes, []);
	assert.equal(result.packet[4], 0); assert.equal(result.packet[5], 0);
	assert.equal(result.networkRequests, 0);
	assert.equal(result.events.at(-1).state, 'error');
	assert.match(result.events.at(-1).error, /Insufficient WebAssembly memory/);
});

test('export modifiers can replace bytes before the resolver reuses the stage cache', async () => {
	const bytes = new Uint8Array([9, 8, 7]);
	const result = await fetchWithAllocation(32, 16, {
		hasCachedFile: true,
		async modifier(url, context) {
			assert.equal(url, '/asset.usd');
			assert.equal(context.operation, 'export');
			assert.equal(context.stageUrl, '/stage.usd');
			assert.equal(context.exportId, 'export-a');
			return bytes.buffer;
		},
	});
	assert.deepEqual(result.writes, [{data: bytes, offset: 32}]);
	assert.equal(result.networkRequests, 0);
});

test('an unchanged URL keeps the cached asset without copying it', async () => {
	const result = await fetchWithAllocation(32, 16, {hasCachedFile: true, modifier: url => url});
	assert.equal(result.packet[6], 1);
	assert.deepEqual(result.writes, []);
	assert.equal(result.networkRequests, 0);
});

test('a cache miss with an unchanged URL can populate the original cache', async () => {
	const result = await fetchWithAllocation(32, 16, {modifier: () => undefined});
	assert.equal(result.packet[6], 2);
	assert.equal(result.writes.length, 1);
});

test('heap copies and result packets use unsigned addresses above two gigabytes', async () => {
	const pointer = 0x80001000, dataPointer = 0x80000100;
	const result = await fetchWithAllocation(pointer | 0, dataPointer | 0);
	assert.equal(result.writes.length, 1); assert.equal(result.writes[0].offset, pointer);
	assert.equal(result.packet[dataPointer >>> 2], pointer);
	assert.equal(result.packet[(dataPointer >>> 2) + 1], 3);
	assert.equal(result.networkRequests, 0);
	assert.equal(result.events.at(-1).state, 'done');
});
