#!/usr/bin/env node
/*
 * Microbenchmark for the JavaScript portion of instantiate_wasm().
 *
 * Run with a recent Node.js:
 *
 *   node tests/bench/wasm-tcg-promotion.js
 *
 * This deliberately does not compile the generated buffers.  V8 caches small
 * synthetic modules, which makes such a benchmark measure the engine's cache
 * rather than the work done by instantiate_wasm().
 */
'use strict';

const { performance } = require('node:perf_hooks');

const rounds = positiveIntegerOr(process.env.ROUNDS, 9);
const iterations = positiveIntegerOr(process.env.ITERATIONS, 50000);
const pending = new Int32Array(new SharedArrayBuffer(4));
const moduleBytes = new Uint8Array(32768);
const imports = new BigInt64Array(128);
const helperFunctions = Array.from({ length: imports.length }, () => () => 0);
let sink;

function positiveIntegerOr(value, fallback)
{
    const number = Number(value);

    return Number.isSafeInteger(number) && number > 0 ? number : fallback;
}

function wasmTableGet(index)
{
    return helperFunctions[index];
}

function buildImports(count)
{
    const helper = { u: () => 1 };

    for (let i = 0; i < count; i++) {
        helper[i] = wasmTableGet(Number(imports[i]));
    }
    return helper;
}

function rejectedBefore(count)
{
    moduleBytes.subarray(0);
    buildImports(count);
    return Atomics.compareExchange(pending, 0, 0, 1);
}

function rejectedAfter(count)
{
    const state = Atomics.compareExchange(pending, 0, 0, 1);

    if (state !== 0) {
        return state;
    }
    buildImports(count);
    moduleBytes.subarray(0);
    return state;
}

function medianNanoseconds(operation, count = iterations)
{
    const samples = [];

    for (let round = 0; round < rounds; round++) {
        sink = operation();
        const start = performance.now();

        for (let i = 0; i < count; i++) {
            sink = operation();
        }
        samples.push((performance.now() - start) * 1e6 / count);
    }
    samples.sort((a, b) => a - b);
    return samples[Math.floor(samples.length / 2)];
}

function report(name, before, after)
{
    const speedup = before / after;
    const saved = (before - after) * 100 / before;

    console.log(`${name.padEnd(28)} before ${before.toFixed(1).padStart(9)} ns` +
                `  after ${after.toFixed(1).padStart(9)} ns` +
                `  ${speedup.toFixed(2)}x (${saved.toFixed(1)}% saved)`);
}

/* A non-zero value models another vCPU owning the compiler slot. */
pending[0] = 1;
for (const helpers of [0, 8, 32, 128]) {
    report(`rejected, ${helpers} helpers`,
           medianNanoseconds(() => rejectedBefore(helpers)),
           medianNanoseconds(() => rejectedAfter(helpers)));
}

for (const bytes of [2048, 8192, 32768]) {
    const source = moduleBytes.subarray(0, Math.min(bytes, moduleBytes.length));

    report(`prepare ${source.length} byte module`,
           medianNanoseconds(() => new Uint8Array(source)),
           medianNanoseconds(() => source.subarray(0)));
}

/* Keep benchmark return values observable to the JavaScript engine. */
void sink;
