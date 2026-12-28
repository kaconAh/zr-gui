// SPDX-License-Identifier: GPL-2.0-or-later
// One transferable RGB input and one recycled RGBA output. The canvas retains
// its pixels after putImageData, so it is safe to transfer this output back.
const littleEndian = new Uint8Array(new Uint32Array([1]).buffer)[0] === 1;
function expandRgb(rgb, rgba) {
  const count = rgb.byteLength / 3;
  let i = 0;
  if (littleEndian) {
    // Three RGB24 words contain four pixels. All loads are aligned, including
    // the final group. The byte loop also handles widths not divisible by four.
    const src = new Uint32Array(rgb, 0, Math.floor(rgb.byteLength / 4));
    const dst = new Uint32Array(rgba);
    for (let j = 0; i + 3 < count; i += 4, j += 3) {
      const a = src[j], b = src[j + 1], c = src[j + 2];
      dst[i]     = 0xff000000 | a;
      dst[i + 1] = 0xff000000 | (a >>> 24) | (b << 8);
      dst[i + 2] = 0xff000000 | (b >>> 16) | (c << 16);
      dst[i + 3] = 0xff000000 | (c >>> 8);
    }
  }
  if (i < count) {
    const src = new Uint8Array(rgb), dst = new Uint8ClampedArray(rgba);
    for (let j = 3 * i; i < count; i++, j += 3) {
      dst[4 * i] = src[j];
      dst[4 * i + 1] = src[j + 1];
      dst[4 * i + 2] = src[j + 2];
      dst[4 * i + 3] = 255;
    }
  }
}

self.onmessage = ({ data: { rgb, rgba } }) => {
  const size = rgb.byteLength / 3 * 4;
  if (rgba?.byteLength !== size) rgba = new ArrayBuffer(size);
  expandRgb(rgb, rgba);
  self.postMessage(rgba, [rgba]);
};
