import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {test} from 'node:test';
import vm from 'node:vm';

const source = await readFile(new URL('../httpResolver/resolver.cpp', import.meta.url), 'utf8');
const start = source.indexOf('EM_ASYNC_JS(void, fetch_asset,');
const body = source.slice(source.indexOf('{', start) + 1, source.indexOf('\n});', start));

async function fetchWithAllocation(pointer, dataPointer = 16) {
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
		},
		fetch: async () => {networkRequests++; throw new Error('Unexpected network retry');},
	});
	const fetchAsset = vm.runInContext(`(async function(route, dataPtr) {${body}})`, context);
	await fetchAsset('/asset.usd', dataPointer);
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

test('heap copies and result packets use unsigned addresses above two gigabytes', async () => {
	const pointer = 0x80001000, dataPointer = 0x80000100;
	const result = await fetchWithAllocation(pointer | 0, dataPointer | 0);
	assert.equal(result.writes.length, 1); assert.equal(result.writes[0].offset, pointer);
	assert.equal(result.packet[dataPointer >>> 2], pointer);
	assert.equal(result.packet[(dataPointer >>> 2) + 1], 3);
	assert.equal(result.networkRequests, 0);
	assert.equal(result.events.at(-1).state, 'done');
});
