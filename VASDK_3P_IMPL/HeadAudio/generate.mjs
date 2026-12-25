// Writes what HeadAudio/ takes from the original JavaScript (https://github.com/met4citizen/HeadAudio,
// MIT, commit fda35c9b21197001787ddebdc877e0cd05ffc52e), given a checkout of it:
//   node generate.mjs <checkout> model  > HeadAudioModel.h
//   node generate.mjs <checkout> golden > tests/golden.h
import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';

const [checkout, what] = process.argv.slice(2);
const load = (path) => import(pathToFileURL(`${checkout}/${path}`));
let now = 1000;
globalThis.AudioWorkletNode = class { constructor() { this.port = { postMessage() {} }; } };
Object.defineProperty(globalThis, 'performance', { value: { now: () => now } });
const { Processor } = await load('modules/processor.mjs');
const { HeadAudio } = await load('modules/headaudio.mjs');
const { Training } = await load('modules/training.mjs');

const bytes = readFileSync(`${checkout}/dist/model-en-mixed.bin`);
const buffer = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length);
const model = [];
for (let at = 0; at < buffer.byteLength; at += 368) model.push(new Training().decodeBinaryRecord(new Float32Array(buffer, at, 92)));

// The original's viseme ids, as va::audio::Viseme.
const visemes = ['AA', 'E', 'I', 'O', 'U', 'PP', 'SS', 'TH', 'DD', 'FF', 'KK', 'NN', 'RR', 'CH', 'Silence'];

if (what === 'model') {
    const list = (values) => '{' + Array.from(values, (v) => { const s = String(v); return /[.e]/.test(s) ? s + 'f' : s + '.0f'; }).join(', ') + '}';
    console.log(`// HeadAudio's English model (dist/model-en-mixed.bin), written by generate.mjs: don't edit.
//
${readFileSync(`${checkout}/LICENSE`, 'utf8').trim().split('\n').map((line) => `// ${line}`.trimEnd()).join('\n')}
#pragma once
#include <VASDK/LipSyncProvider.h>

namespace va::thirdparty::lipsync {

/// One sound of the model: its features' mean, and the lower triangle of their inverse covariance, row by row.
struct HeadAudioSound {
    va::audio::Viseme viseme;
    float mean[12];
    float inverseCovariance[78];
};

constexpr HeadAudioSound kHeadAudioModel[] = {`);
    for (const sound of model) {
        console.log(`    {va::audio::Viseme::${visemes[sound.viseme]}, // ${sound.phoneme}\n     ${list(sound.mu)},\n     ${list(sound.sigmaInvLower)}},`);
    }
    console.log('};\n\n} // namespace va::thirdparty::lipsync');
} else {
    // The signal of tests/headaudio_test.cpp: pulses (voice) and noise (hiss) through two resonances.
    const segments = [[0, 0, 0, 0], [730, 1090, 1, 0], [270, 2290, 1, 0], [300, 870, 1, 0], [0, 0, 0, 0.02], [4500, 6500, 0, 1],
        [570, 840, 1, 0], [250, 1000, 0.15, 0], [530, 1840, 1, 0], [2500, 4000, 0, 1], [0, 0, 0, 0], [660, 1720, 1, 0],
        [1400, 7000, 0, 0.4], [440, 1020, 1, 0], [300, 2700, 0.5, 0.2], [0, 0, 0, 0]];
    const samples = new Float32Array(segments.length * 2400);
    let seed = 1, n = 0;
    for (const [first, second, voice, hiss] of segments) {
        const c1 = 2 * 0.97 * Math.cos(2 * Math.PI * first / 16000), c2 = 2 * 0.95 * Math.cos(2 * Math.PI * second / 16000);
        let a1 = 0, a2 = 0, b1 = 0, b2 = 0;
        for (let i = 0; i < 2400; i++, n++) {
            seed = (seed * 16807) % 2147483647;
            const x = voice * (n % 128 === 0 ? 1 : 0) + hiss * 0.1 * (seed / 1073741823.5 - 1);
            const a = x + c1 * a1 - 0.97 * 0.97 * a2; a2 = a1; a1 = a;
            const b = 0.1 * a + c2 * b1 - 0.95 * 0.95 * b2; b2 = b1; b1 = b;
            samples[n] = 0.08 * b;
        }
    }
    const node = new HeadAudio(null);
    const weights = {};
    node.onvalue = (name, value) => { weights[name] = value; };
    const processor = new Processor({ sampleRate: 16000 }, { port: { postMessage: (message) => node._onmessage({ data: message }) } });
    // The provider resamples with the core's resampler: at 16 kHz that passes samples as they are.
    processor.downsamplePolyFilter = processor.downsamplePolyFilter.map((taps) => taps.map((_, i) => (i === taps.length - 1 ? 1 : 0)));
    processor.classifier.import({ model });
    console.log(`// The mouth shapes of the original HeadAudio for the test's signal, written by ../generate.mjs: don't edit.
// One line per 16 ms: "<viseme> <weight in thousandths>" for each shape of 1 or more, Silence left out.
#pragma once
constexpr const char* kGoldenShapes[] = {`);
    for (let at = 0; at + 256 <= samples.length; at += 256, now += 16) {
        processor.process(samples.subarray(at, at + 256));
        node.update(16);
        const line = visemes.map((name, i) => [name, Math.round(1000 * (weights[node.visemeNames[i]] || 0))]).filter(([, value]) => value > 0);
        console.log(`    "${line.map((entry) => entry.join(' ')).join(' ')}",`);
    }
    console.log('};');
}
