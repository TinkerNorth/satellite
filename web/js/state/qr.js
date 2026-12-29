// SPDX-License-Identifier: LGPL-3.0-or-later
// Compact ISO/IEC 18004 Byte-mode ECC-L QR SVG renderer (Versions 1..10, <= 271 bytes)
// using Dish QR tokens exclusively (zero raw hex literals).

import { esc } from './format.js';

// Version specs for ECC-L: [totalCodewords, ecPerBlock, numBlocks, alignCenters]
const QR_SPECS = [
  null,
  [26, 7, 1, []],
  [44, 10, 1, [6, 18]],
  [70, 15, 1, [6, 22]],
  [100, 20, 1, [6, 26]],
  [134, 26, 1, [6, 30]],
  [172, 18, 2, [6, 34]],
  [196, 20, 2, [6, 22, 38]],
  [242, 24, 2, [6, 24, 42]],
  [292, 30, 2, [6, 26, 46]],
  [346, 18, 4, [6, 28, 50]],
];

export function buildQrSvg(text, ariaLabel) {
  if (!text || typeof text !== 'string') return '';
  const data = typeof TextEncoder === 'function'
    ? Array.from(new TextEncoder().encode(text))
    : Array.from(text, (c) => c.charCodeAt(0) & 0xff);

  let ver = 0;
  for (let v = 1; v < QR_SPECS.length; v++) {
    const cap = QR_SPECS[v][0] - QR_SPECS[v][1] * QR_SPECS[v][2];
    const headerBytes = v >= 10 ? 3 : 2;
    if (data.length + headerBytes <= cap) {
      ver = v;
      break;
    }
  }
  if (!ver) return '';
  const [totalCw, ecPerBlock, numBlocks, align] = QR_SPECS[ver];
  const dataCap = totalCw - ecPerBlock * numBlocks;

  // GF(256) with primitive poly 0x11D
  const gfExp = new Uint8Array(512);
  const gfLog = new Uint8Array(256);
  for (let i = 0, x = 1; i < 255; i++) {
    gfExp[i] = x;
    gfExp[i + 255] = x;
    gfLog[x] = i;
    x = (x << 1) ^ (x & 0x80 ? 0x11d : 0);
  }
  const gfMul = (a, b) => (a && b ? gfExp[gfLog[a] + gfLog[b]] : 0);
  const rsGen = (deg) => {
    let g = [1];
    for (let i = 0; i < deg; i++) {
      const next = new Array(g.length + 1).fill(0);
      for (let j = 0; j < g.length; j++) {
        next[j] ^= g[j];
        next[j + 1] ^= gfMul(g[j], gfExp[i]);
      }
      g = next;
    }
    return g;
  };
  const rsEcc = (msg, deg) => {
    const gen = rsGen(deg);
    const out = new Array(deg).fill(0);
    for (let i = 0; i < msg.length; i++) {
      const f = msg[i] ^ out.shift();
      out.push(0);
      if (f) {
        for (let j = 0; j < deg; j++) out[j] ^= gfMul(gen[j + 1], f);
      }
    }
    return out;
  };

  // Encode Byte-mode bitstream
  const bits = [];
  const pushBits = (val, n) => {
    for (let i = n - 1; i >= 0; i--) bits.push((val >> i) & 1);
  };
  pushBits(0b0100, 4);
  pushBits(data.length, ver >= 10 ? 16 : 8);
  for (const b of data) pushBits(b, 8);
  const maxBits = dataCap * 8;
  pushBits(0, Math.min(4, maxBits - bits.length));
  while (bits.length % 8 !== 0) bits.push(0);
  const codewords = [];
  for (let i = 0; i < bits.length; i += 8) {
    let b = 0;
    for (let j = 0; j < 8; j++) b = (b << 1) | bits[i + j];
    codewords.push(b);
  }
  for (let p = 0; codewords.length < dataCap; p++) codewords.push(p & 1 ? 0x11 : 0xec);

  // Split blocks & interleave
  const shortLen = Math.floor(dataCap / numBlocks);
  const numLong = dataCap % numBlocks;
  const dataBlocks = [];
  const ecBlocks = [];
  for (let b = 0, off = 0; b < numBlocks; b++) {
    const len = shortLen + (b >= numBlocks - numLong ? 1 : 0);
    const blk = codewords.slice(off, off + len);
    off += len;
    dataBlocks.push(blk);
    ecBlocks.push(rsEcc(blk, ecPerBlock));
  }
  const stream = [];
  for (let i = 0; i < shortLen + 1; i++) {
    for (let b = 0; b < numBlocks; b++) {
      if (i < dataBlocks[b].length) stream.push(dataBlocks[b][i]);
    }
  }
  for (let i = 0; i < ecPerBlock; i++) {
    for (let b = 0; b < numBlocks; b++) stream.push(ecBlocks[b][i]);
  }

  const size = ver * 4 + 17;
  const grid = Array.from({ length: size }, () => new Int8Array(size));
  const func = Array.from({ length: size }, () => new Uint8Array(size));
  const setFunc = (r, c, v) => {
    if (r >= 0 && r < size && c >= 0 && c < size) {
      grid[r][c] = v ? 1 : 0;
      func[r][c] = 1;
    }
  };
  const finder = (r0, c0) => {
    for (let dr = -1; dr <= 7; dr++) {
      for (let dc = -1; dc <= 7; dc++) {
        const d = Math.max(Math.abs(dr - 3), Math.abs(dc - 3));
        setFunc(r0 + dr, c0 + dc, d === 0 || d === 1 || d === 3);
      }
    }
  };
  finder(0, 0);
  finder(0, size - 7);
  finder(size - 7, 0);
  for (let i = 8; i < size - 8; i++) {
    setFunc(6, i, (i & 1) === 0);
    setFunc(i, 6, (i & 1) === 0);
  }
  for (const r of align) {
    for (const c of align) {
      if (func[r][c]) continue;
      for (let dr = -2; dr <= 2; dr++) {
        for (let dc = -2; dc <= 2; dc++) {
          const d = Math.max(Math.abs(dr), Math.abs(dc));
          setFunc(r + dr, c + dc, d === 0 || d === 2);
        }
      }
    }
  }
  // Reserve format & version bits
  for (let i = 0; i < 9; i++) {
    setFunc(8, i, 0);
    setFunc(i, 8, 0);
  }
  for (let i = 0; i < 8; i++) {
    setFunc(8, size - 1 - i, 0);
    setFunc(size - 1 - i, 8, 0);
  }
  setFunc(size - 8, 8, 1);
  if (ver >= 7) {
    let rem = ver;
    for (let i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >>> 11) * 0x1f25);
    const vBits = (ver << 12) | rem;
    for (let i = 0; i < 18; i++) {
      const bit = (vBits >>> i) & 1;
      const a = size - 11 + (i % 3);
      const b = Math.floor(i / 3);
      setFunc(a, b, bit);
      setFunc(b, a, bit);
    }
  }

  // Place data bits (mask 0: (r + c) % 2 === 0)
  let bitIdx = 0;
  for (let col = size - 1; col >= 1; col -= 2) {
    if (col === 6) col = 5;
    const upward = ((col + 1) & 2) === 0;
    for (let step = 0; step < size; step++) {
      const r = upward ? size - 1 - step : step;
      for (let dx = 0; dx < 2; dx++) {
        const c = col - dx;
        if (func[r][c]) continue;
        const raw = bitIdx < stream.length * 8
          ? ((stream[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1)
          : 0;
        bitIdx++;
        grid[r][c] = raw ^ (((r + c) & 1) === 0 ? 1 : 0);
      }
    }
  }

  // Format info for ECC-L (01) + Mask 0 (000) -> 0b01000 -> BCH + XOR 0x5412 = 0x77C4
  const fmt = 0x77c4;
  for (let i = 0; i <= 5; i++) setFunc(8, i, (fmt >> i) & 1);
  setFunc(8, 7, (fmt >> 6) & 1);
  setFunc(8, 8, (fmt >> 7) & 1);
  setFunc(7, 8, (fmt >> 8) & 1);
  for (let i = 9; i < 15; i++) setFunc(14 - i, 8, (fmt >> i) & 1);
  for (let i = 0; i < 8; i++) setFunc(size - 1 - i, 8, (fmt >> i) & 1);
  for (let i = 8; i < 15; i++) setFunc(8, size - 15 + i, (fmt >> i) & 1);
  setFunc(size - 8, 8, 1);

  const q = 4;
  const total = size + q * 2;
  let d = '';
  for (let r = 0; r < size; r++) {
    for (let c = 0; c < size; c++) {
      if (grid[r][c]) d += 'M' + (c + q) + ' ' + (r + q) + 'h1v1h-1z';
    }
  }
  const label = ariaLabel ? ' aria-label="' + esc(ariaLabel) + '"' : '';
  return '<svg class="pin-qr-svg" role="img"' + label + ' viewBox="0 0 ' + total + ' ' + total +
    '" shape-rendering="crispEdges">' +
    '<rect width="' + total + '" height="' + total + '" fill="var(--dish-qr-quiet-zone)"/>' +
    '<path d="' + d + '" fill="var(--dish-qr-module)"/></svg>';
}
