#!/usr/bin/env node
// Shrinks ggml-org's ZONOS3-Mini projector for InferDeck's zonos3 runtime.
// Drops the voice-cloning encoder and the preset voices, stores the large
// matrices as F16, and adds one placeholder voice row that the runtime replaces
// with the configured speaker.
// Usage: node pack-zonos3-projector.mjs <mmproj-ZONOS3-Mini-F32.gguf> <output.gguf>
import fs from 'node:fs';

const [source, target] = process.argv.slice(2);
if (!source || !target) {
  console.error('usage: pack-zonos3-projector.mjs <mmproj-ZONOS3-Mini-F32.gguf> <output.gguf>');
  process.exit(2);
}
if (fs.existsSync(target)) {
  console.error(`refusing to overwrite ${target}`);
  process.exit(1);
}

const F32 = 0, F16 = 1, STRING = 8, ARRAY = 9, BOOL = 7;
const SCALAR_BYTES = { 0: 1, 1: 1, 2: 2, 3: 2, 4: 4, 5: 4, 6: 4, 7: 1, 10: 8, 11: 8, 12: 8 };
const input = fs.openSync(source, 'r');
const header = Buffer.alloc(Math.min(fs.fstatSync(input).size, 16 << 20));
fs.readSync(input, header, 0, header.length, 0);
let cursor = 0;
const u32 = () => { cursor += 4; return header.readUInt32LE(cursor - 4); };
const u64 = () => { cursor += 8; return Number(header.readBigUInt64LE(cursor - 8)); };
const text = () => { const n = u64(); cursor += n; return header.toString('utf8', cursor - n, cursor); };
const skip = type => {
  if (type === STRING) text();
  else if (type === ARRAY) { const item = u32(), n = u64(); for (let i = 0; i < n; i++) skip(item); }
  else if (SCALAR_BYTES[type]) cursor += SCALAR_BYTES[type];
  else throw new Error(`unknown metadata type ${type}`);
};
if (header.toString('latin1', 0, 4) !== 'GGUF') throw new Error('not a GGUF file');
cursor = 4;
const version = u32(), tensorCount = u64(), keyCount = u64();

const metadata = [];
let alignment = 32, projector = '';
for (let i = 0; i < keyCount; i++) {
  const start = cursor, key = text(), type = u32(), at = cursor;
  skip(type);
  if (key === 'general.alignment') alignment = header.readUInt32LE(at);
  if (key === 'clip.gen.audio.projector_type') { cursor = at; projector = text(); }
  if (key === 'clip.gen.audio.default_voice') continue;
  const entry = Buffer.from(header.subarray(start, cursor));
  if (key === 'clip.has_audio_encoder') {
    if (type !== BOOL) throw new Error('clip.has_audio_encoder is not a bool');
    entry[entry.length - 1] = 0;
  }
  metadata.push(entry);
}
if (projector !== 'zonos3_gen') throw new Error(`expected a zonos3_gen projector, found '${projector}'`);

const pad = n => Math.ceil(n / alignment) * alignment;
const tensors = [];
for (let i = 0; i < tensorCount; i++) {
  const name = text(), dims = Array.from({ length: u32() }, u64), type = u32(), offset = u64();
  if (type !== F32) throw new Error(`${name}: expected F32`);
  tensors.push({ name, dims, offset, count: dims.reduce((a, b) => a * b, 1) });
}
const sourceData = pad(cursor);
const matrix = /\.(in|out|qkv|wo|ffn1|ffn2|pw1|pw2|head|out_embd)\.weight$|\.res\.table$/;
const kept = tensors
  .filter(t => t.name.startsWith('a.gen.') || t.name.startsWith('a.spk.proj.'))
  .map(t => ({ ...t, type: t.name.startsWith('a.gen.') && t.dims.length === 2 && matrix.test(t.name) ? F16 : F32 }));
const width = kept.find(t => t.name === 'a.spk.proj.bias').count;
kept.push({ name: 'voice.configured', dims: [width], count: width, type: F32, offset: -1 });

const le = (n, bytes) => { const b = Buffer.alloc(bytes); bytes === 4 ? b.writeUInt32LE(n) : b.writeBigUInt64LE(BigInt(n)); return b; };
const string = s => Buffer.concat([le(Buffer.byteLength(s), 8), Buffer.from(s)]);
let offset = 0;
const infos = kept.map(t => {
  t.bytes = t.count * (t.type === F16 ? 2 : 4);
  const info = Buffer.concat([string(t.name), le(t.dims.length, 4), ...t.dims.map(d => le(d, 8)), le(t.type, 4), le(offset, 8)]);
  offset += pad(t.bytes);
  return info;
});
const head = Buffer.concat([Buffer.from('GGUF'), le(version, 4), le(kept.length, 8), le(metadata.length, 8), ...metadata, ...infos]);

const bits = new Uint32Array(1), float = new Float32Array(bits.buffer);
const half = value => { // round to nearest even, as ggml does
  float[0] = value;
  const x = bits[0], sign = (x >>> 16) & 0x8000, magnitude = x & 0x7fffffff;
  if (magnitude >= 0x477ff000) return sign | (magnitude > 0x7f800000 ? 0x7e00 : 0x7c00);
  if (magnitude < 0x38800000) {
    const scaled = Math.abs(value) * 16777216, floor = Math.floor(scaled), rest = scaled - floor;
    return sign | (rest > 0.5 || (rest === 0.5 && floor & 1) ? floor + 1 : floor);
  }
  const base = (magnitude - 0x38000000) >>> 13, rest = magnitude & 0x1fff;
  return sign | (rest > 0x1000 || (rest === 0x1000 && base & 1) ? base + 1 : base);
};
if (half(1) !== 0x3c00 || half(-2) !== 0xc000 || half(65504) !== 0x7bff || half(2 ** -24) !== 1 || half(1 + 2 ** -11) !== 0x3c00) {
  throw new Error('half conversion self-check failed');
}

const partial = `${target}.partial`;
const output = fs.openSync(partial, 'wx');
const write = b => { for (let n = 0; n < b.length;) n += fs.writeSync(output, b, n); };
write(head); write(Buffer.alloc(pad(head.length) - head.length));
for (const t of kept) {
  const raw = Buffer.alloc(t.count * 4);
  if (t.offset >= 0 && fs.readSync(input, raw, 0, raw.length, sourceData + t.offset) !== raw.length) throw new Error(`${t.name}: truncated`);
  let data = raw;
  if (t.type === F16) {
    const from = new Float32Array(raw.buffer, raw.byteOffset, t.count), to = new Uint16Array(t.count);
    for (let i = 0; i < t.count; i++) to[i] = half(from[i]);
    data = Buffer.from(to.buffer);
  }
  write(data); write(Buffer.alloc(pad(t.bytes) - t.bytes));
}
fs.closeSync(output);
fs.renameSync(partial, target);
console.log(`${target}: ${kept.length} tensors, ${fs.statSync(target).size} bytes`);
