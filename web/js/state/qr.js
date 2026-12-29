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

export const QR_MAX_BYTES = 271;

const QR_MASKS = [
  (r, c) => ((r + c) & 1) === 0,
  (r) => (r & 1) === 0,
  (_r, c) => c % 3 === 0,
  (r, c) => (r + c) % 3 === 0,
  (r, c) => (((r >> 1) + Math.floor(c / 3)) & 1) === 0,
  (r, c) => ((r * c) & 1) + ((r * c) % 3) === 0,
  (r, c) => ((((r * c) & 1) + ((r * c) % 3)) & 1) === 0,
  (r, c) => ((((r + c) & 1) + ((r * c) % 3)) & 1) === 0,
];

function qrFormatBits(mask) {
  const data = (0b01 << 3) | (mask & 7);
  let rem = data << 10;
  for (let i = 14; i >= 10; i--) {
    if ((rem >> i) & 1) rem ^= 0x537 << (i - 10);
  }
  return ((data << 10) | rem) ^ 0x5412;
}

function qrPenalty(grid, size) {
  let score = 0;
  let dark = 0;
  for (let r = 0; r < size; r++) {
    let rowRun = 1;
    let colRun = 1;
    let rowBits = 0;
    let colBits = 0;
    for (let c = 0; c < size; c++) {
      const rv = grid[r][c];
      const cv = grid[c][r];
      dark += rv;
      if (c > 0) {
        if (rv === grid[r][c - 1]) rowRun++;
        else { if (rowRun >= 5) score += rowRun - 2; rowRun = 1; }
        if (cv === grid[c - 1][r]) colRun++;
        else { if (colRun >= 5) score += colRun - 2; colRun = 1; }
      }
      rowBits = ((rowBits << 1) | rv) & 0x7ff;
      colBits = ((colBits << 1) | cv) & 0x7ff;
      if (c >= 10) {
        if (rowBits === 0x5d0 || rowBits === 0x05d) score += 40;
        if (colBits === 0x5d0 || colBits === 0x05d) score += 40;
      }
      if (r + 1 < size && c + 1 < size &&
          rv === grid[r][c + 1] && rv === grid[r + 1][c] && rv === grid[r + 1][c + 1]) {
        score += 3;
      }
    }
    if (rowRun >= 5) score += rowRun - 2;
    if (colRun >= 5) score += colRun - 2;
  }
  return score + Math.floor(Math.abs((dark * 100) / (size * size) - 50) / 5) * 10;
}

export function encodeQrMatrix(text) {
  if (!text || typeof text !== 'string') return null;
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
  if (!ver) {
    throw new RangeError('QR payload exceeds ' + QR_MAX_BYTES + ' bytes (' + data.length + ')');
  }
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

  // Place unmasked data bits into base grid
  let bitIdx = 0;
  for (let col = size - 1; col >= 1; col -= 2) {
    if (col === 6) col = 5;
    const upward = ((col + 1) & 2) === 0;
    for (let step = 0; step < size; step++) {
      const r = upward ? size - 1 - step : step;
      for (let dx = 0; dx < 2; dx++) {
        const c = col - dx;
        if (func[r][c]) continue;
        grid[r][c] = bitIdx < stream.length * 8
          ? ((stream[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1)
          : 0;
        bitIdx++;
      }
    }
  }

  // Evaluate all 8 ISO/IEC 18004 masks and pick the lowest-penalty candidate
  let bestMask = 0;
  let bestPenalty = Infinity;
  let bestGrid = null;
  let mask0Penalty = Infinity;
  for (let m = 0; m < 8; m++) {
    const cand = grid.map((row) => Int8Array.from(row));
    const maskFn = QR_MASKS[m];
    for (let r = 0; r < size; r++) {
      for (let c = 0; c < size; c++) {
        if (!func[r][c] && maskFn(r, c)) cand[r][c] ^= 1;
      }
    }
    const fmt = qrFormatBits(m);
    for (let i = 0; i <= 5; i++) cand[8][i] = (fmt >> i) & 1;
    cand[8][7] = (fmt >> 6) & 1;
    cand[8][8] = (fmt >> 7) & 1;
    cand[7][8] = (fmt >> 8) & 1;
    for (let i = 9; i < 15; i++) cand[14 - i][8] = (fmt >> i) & 1;
    for (let i = 0; i < 8; i++) cand[size - 1 - i][8] = (fmt >> i) & 1;
    for (let i = 8; i < 15; i++) cand[8][size - 15 + i] = (fmt >> i) & 1;
    cand[size - 8][8] = 1;
    const pen = qrPenalty(cand, size);
    if (m === 0) mask0Penalty = pen;
    if (pen < bestPenalty) {
      bestPenalty = pen;
      bestMask = m;
      bestGrid = cand;
    }
  }
  return { version: ver, size, mask: bestMask, penalty: bestPenalty, mask0Penalty, grid: bestGrid };
}

export function buildQrSvg(text, ariaLabel) {
  let encoded;
  try {
    encoded = encodeQrMatrix(text);
  } catch (e) {
    return '';
  }
  if (!encoded) return '';
  const { size, grid } = encoded;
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
