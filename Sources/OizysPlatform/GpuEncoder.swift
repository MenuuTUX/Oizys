import Foundation
import IOSurface
import Metal

// The whole scanout pass on the GPU: fingerprint, damage ledger, codec and record framing.
// Swift binds Metal; the format itself is defined by wht.c and driver.c, and
// Tests/test_gpu_encoder.py holds this to the same bytes.
//
// Everything lives in shared memory, so the finished frame is handed to USB without a copy.
private let shaderSource = """
#include <metal_stdlib>
using namespace metal;

constant uint COLS = 30, ROWS = 68, STRIPS = COLS * ROWS;
constant uint WIDTH = 1920, HEIGHT = 1080;
constant uint SLOT = \(slotBytes);
constant uint REPEATS = \(OIZYS_DOCK_BUFFERS + 1);
constant uint STRIDE_CAP = 0x0ff0;
constant uint NONE = 0xffffffff;
constant uint KEYFRAME = 1, RECODE = 2, REPLAY = 4, USE_LUT = 8;

struct Params { uint flags; uint head; };
struct Result { uint changed, owed, repeats, length; atomic_uint error; };

// wht.c's tables in 8x8 memory order, four coefficients at a time. The transform here is
// unscaled, so each shift is wht.c's less the 6 bits of its scale.
constant ushort4 SHIFT[2][16] = {
    {ushort4(6, 4, 4, 4), ushort4(5, 5, 5, 5), ushort4(4, 5, 4, 4), ushort4(5, 5, 5, 5),
     ushort4(4, 4, 5, 5), ushort4(5, 5, 5, 5), ushort4(4, 4, 5, 5), ushort4(5, 5, 5, 5),
     ushort4(5, 5, 5, 5), ushort4(6, 6, 6, 6), ushort4(5, 5, 5, 5), ushort4(6, 6, 6, 6),
     ushort4(5, 5, 5, 5), ushort4(6, 6, 6, 6), ushort4(5, 5, 5, 5), ushort4(6, 6, 6, 6)},
    {ushort4(4, 4, 2, 2), ushort4(1, 1, 1, 1), ushort4(4, 5, 2, 2), ushort4(1, 1, 1, 1),
     ushort4(2, 2, 3, 3), ushort4(1, 1, 1, 1), ushort4(2, 2, 3, 3), ushort4(1, 1, 1, 1),
     ushort4(1, 1, 1, 1), ushort4(2, 2, 2, 2), ushort4(1, 1, 1, 1), ushort4(2, 2, 2, 2),
     ushort4(1, 1, 1, 1), ushort4(2, 2, 2, 2), ushort4(1, 1, 1, 1), ushort4(2, 2, 2, 2)}};
// All ones where luma truncates positive values.
constant short4 MIXED[16] =
    {short4(0, 0, 0, 0), short4(-1, -1, -1, -1), short4(0, 0, 0, 0), short4(-1, -1, -1, -1),
     short4(0, 0, 0, 0), short4(-1, -1, -1, -1), short4(0, 0, 0, 0), short4(-1, -1, -1, -1),
     short4(-1, -1, -1, -1), short4(0, 0, 0, 0), short4(-1, -1, -1, -1), short4(0, 0, 0, 0),
     short4(-1, -1, -1, -1), short4(0, 0, 0, 0), short4(-1, -1, -1, -1), short4(0, 0, 0, 0)};
// Order on the wire: 63, 1, 62, 2, ... Zero marks the DC coefficient.
constant ushort4 RANK[16] =
    {ushort4(0, 1, 4, 5), ushort4(16, 20, 17, 21), ushort4(2, 3, 6, 7), ushort4(24, 28, 25, 29),
     ushort4(8, 9, 12, 13), ushort4(18, 22, 19, 23), ushort4(10, 11, 14, 15), ushort4(26, 30, 27, 31),
     ushort4(32, 36, 33, 37), ushort4(48, 52, 49, 53), ushort4(40, 44, 41, 45), ushort4(56, 60, 57, 61),
     ushort4(34, 38, 35, 39), ushort4(50, 54, 51, 55), ushort4(42, 46, 43, 47), ushort4(58, 62, 59, 63)};
constant uchar OFFSET_AT[64] = {
    0, 1, 8, 9, 2, 3, 10, 11, 16, 17, 24, 25, 18, 19, 26, 27,
    4, 6, 20, 22, 5, 7, 21, 23, 12, 14, 28, 30, 13, 15, 29, 31,
    32, 34, 48, 50, 33, 35, 49, 51, 40, 42, 56, 58, 41, 43, 57, 59,
    36, 38, 52, 54, 37, 39, 53, 55, 44, 46, 60, 62, 45, 47, 61, 63};
constant uchar SCAN_AT[64] = {
    0, 63, 1, 62, 2, 61, 3, 60, 4, 59, 5, 58, 6, 57, 7, 56,
    8, 55, 9, 54, 10, 53, 11, 52, 12, 51, 13, 50, 14, 49, 15, 48,
    16, 47, 17, 46, 18, 45, 19, 44, 20, 43, 21, 42, 22, 41, 23, 40,
    24, 39, 25, 38, 26, 37, 27, 36, 28, 35, 29, 34, 30, 33, 31, 32};

// x: the bits, least significant first; y: how many. See make_symbol in wht.c.
static uint2 symbol(int value, uint cap) {
    if (value == 0) return uint2(0, 1);
    uint magnitude = abs(value);
    uint category = 32 - clz(magnitude);
    if (category > cap) { category = cap; magnitude = (1u << cap) - 1; }
    uint word = (1u << category) - 1;
    uint count = category < cap ? category + 1 : category;
    uint offset_bits = category - 1;
    if (offset_bits) {
        uint offset = magnitude - (1u << (category - 1));
        word |= (reverse_bits(offset) >> (32 - offset_bits)) << count;
        count += offset_bits;
    }
    word |= uint(value > 0) << count;
    return uint2(word, count + 1);
}

static uint mix32(uint h) {
    h ^= h >> 16; h *= 0x85ebca6b; h ^= h >> 13; h *= 0xc2b2ae35; h ^= h >> 16;
    return h;
}

// Fingerprint, transform and entropy-code one 8x8 block. One thread per block, no
// threadgroup memory and no barriers: those kept most of the GPU idle, and at the low clock
// a paced workload gets that was the difference between 30 and 60 frames a second. The
// loops are unrolled so the pixels stay in registers.
constant uint WORDS = \(symbolWords);

kernel void encode_block(texture2d<float, access::read> source [[texture(0)]],
                         device const uchar *mark [[buffer(0)]],
                         constant uchar *lut [[buffer(1)]],
                         constant Params &params [[buffer(2)]],
                         device uint2 *sums [[buffer(3)]],
                         device uint2 *planes [[buffer(4)]],
                         device uint *symbols [[buffer(5)]],
                         uint2 position [[thread_position_in_grid]]) {
    const uint strip = position.y / 2 * COLS + position.x / 8;
    if (!mark[strip]) return;
    const uint block = (position.y & 1) * 8 + (position.x & 7);
    const uint2 corner = position * 8;
    // Rows past the bottom edge stay black, untouched by the colour tables.
    const bool inside = corner.y < HEIGHT;
    const bool toned = inside && (params.flags & USE_LUT);

    // Blue and red differences, then luma. Even entries are columns 0-3 of a row, odd 4-7.
    short4 v[3][16];
    // The change detector mixes each pixel with its position, so the blocks of a strip can
    // be summed in any order.
    uint2 sum = 0;
    #pragma clang loop unroll(full)
    for (uint y = 0; y < 8; y++) {
        #pragma clang loop unroll(full)
        for (uint side = 0; side < 2; side++) {
            short4 red, green, blue;
            #pragma clang loop unroll(full)
            for (uint i = 0; i < 4; i++) {
                const uint x = side * 4 + i;
                const float4 texel = inside ? source.read(corner + uint2(x, y)) : float4(0);
                const uint pixel = pack_float_to_unorm4x8(texel);
                const uint at = (block * 64 + y * 8 + x + 1) * 0x9e3779b1;
                sum += uint2(mix32(pixel ^ at),
                             mix32((pixel + 0x7f4a7c15) * 0xcc9e2d51 ^ reverse_bits(at)));
                ushort3 c = ushort3(pixel & 255, (pixel >> 8) & 255, (pixel >> 16) & 255);
                if (toned) c = ushort3(lut[c.r], lut[256 + c.g], lut[512 + c.b]);
                red[i] = c.r; green[i] = c.g; blue[i] = c.b;
            }
            blue -= green; red -= green;
            v[0][y * 2 + side] = blue;
            v[1][y * 2 + side] = red;
            v[2][y * 2 + side] = green + ((red + blue) >> 2);
        }
    }
    sums[strip * 16 + block] = sum;

    #pragma clang loop unroll(full)
    for (uint plane = 0; plane < 3; plane++) {
        const uint t = strip * 48 + block * 3 + plane;
        // Three levels of the Haar pyramid: rows, then columns, sums before differences.
        #pragma clang loop unroll(full)
        for (ushort y = 0; y < 16; y += 2) {
            const short4 even = short4(v[plane][y].xz, v[plane][y + 1].xz), odd = short4(v[plane][y].yw, v[plane][y + 1].yw);
            v[plane][y] = even + odd; v[plane][y + 1] = even - odd;
        }
        short4 w[16];
        #pragma clang loop unroll(full)
        for (ushort y = 0; y < 4; y++) {
        #pragma clang loop unroll(full)
        for (ushort side = 0; side < 2; side++) {
                w[y * 2 + side] = v[plane][y * 4 + side] + v[plane][y * 4 + 2 + side];
                w[y * 2 + 8 + side] = v[plane][y * 4 + side] - v[plane][y * 4 + 2 + side];
            }
        }
        {
            const short4 r0 = short4(w[0].xz + w[0].yw, w[0].xz - w[0].yw);
            const short4 r1 = short4(w[2].xz + w[2].yw, w[2].xz - w[2].yw);
            const short4 r2 = short4(w[4].xz + w[4].yw, w[4].xz - w[4].yw);
            const short4 r3 = short4(w[6].xz + w[6].yw, w[6].xz - w[6].yw);
            w[0] = r0 + r1; w[2] = r2 + r3; w[4] = r0 - r1; w[6] = r2 - r3;
            const short2 s0 = short2(w[0].x + w[0].y, w[0].x - w[0].y);
            const short2 s1 = short2(w[2].x + w[2].y, w[2].x - w[2].y);
            w[0].xy = s0 + s1; w[2].xy = s0 - s1;
        }

        const bool luma = plane == 2;
        short4 coefficients[16];
        ulong used = 0;
        #pragma clang loop unroll(full)
        for (ushort i = 0; i < 16; i++) {
            const ushort4 shift = SHIFT[luma][i];
            const short4 bias = select(short4(1) << short4(shift - 1), short4(0), bool4(luma) && MIXED[i] != 0 && w[i] >= 0);
            const short4 q = (w[i] + bias) >> short4(shift);
            coefficients[i] = q;
            const ushort4 r = RANK[i];
            #pragma clang loop unroll(full)
            for (ushort k = 0; k < 4; k++) used |= ulong(q[k] != 0) << r[k];
        }
        used &= ~1ul;
        const uint last = used ? 63 - uint(clz(used)) : 0;
        device uint *out = symbols + t * WORDS;
        uint held = 0, bits = 0, next = 1;
        const uint ac_cap = luma ? 9 : 10;
        while (used) {
            // A zero coefficient is a single 0 bit, so a run of them only moves the cursor.
            const uint rank = ctz(used);
            used &= used - 1;
            const uint from = bits >> 5;
            bits += rank - next;
            next = rank + 1;
            if (bits >> 5 != from) {
                out[from] = held; held = 0;
                for (uint i = from + 1; i < bits >> 5; i++) out[i] = 0;
            }
            const uint place = OFFSET_AT[rank];
            const uint2 s = symbol(coefficients[place >> 2][place & 3], ac_cap);
            const uint at = bits & 31;
            held |= s.x << at;
            if (at + s.y >= 32) { out[bits >> 5] = held; held = at ? s.x >> (32 - at) : 0; }
            bits += s.y;
        }
        if (bits & 31) out[bits >> 5] = held;
        planes[t] = uint2((coefficients[0].x & 0xffff) | uint(SCAN_AT[last]) << 16, bits);
    }
}

struct Writer {
    device uint *out; uint index, held, fill;
    void append(uint word, uint count) {
        held |= word << fill;
        if (fill + count >= 32) {
            if (index < SLOT / 4) out[index] = held;
            index++;
            held = fill ? word >> (32 - fill) : 0;
        }
        fill = (fill + count) & 31;
    }
    uint bytes() const { return index * 4 + (fill + 7) / 8; }
};

// Decide whether a strip changed and splice its blocks into the cached body: positions, DC
// deltas, then the two rows of AC bits. One thread per strip.
kernel void encode_strip(device const uchar *mark [[buffer(0)]],
                         device uint2 *hashes [[buffer(1)]],
                         device uchar *changed [[buffer(2)]],
                         device uint *lengths [[buffer(3)]],
                         device uint *bodies [[buffer(4)]],
                         device const uint2 *sums [[buffer(5)]],
                         device const uint2 *planes [[buffer(6)]],
                         device const uint *symbols [[buffer(7)]],
                         device Result &result [[buffer(8)]],
                         constant Params &params [[buffer(9)]],
                         uint strip [[thread_position_in_grid]]) {
    if (!mark[strip]) { changed[strip] = 0; return; }
    uint2 fresh = 0;
    for (uint i = 0; i < 16; i++) fresh += sums[strip * 16 + i];
    const bool moved = lengths[strip] == 0 || any(fresh != hashes[strip]);
    changed[strip] = moved;
    hashes[strip] = fresh;
    if (!moved && !(params.flags & RECODE)) return;
    planes += strip * 48;
    symbols += strip * 48 * WORDS;
    Writer w = {bodies + strip * (SLOT / 4), 4, 0, 0};
    for (uint i = 0; i < 48; i++) {
        const int scan = planes[i].x >> 16;
        const uint2 s = symbol(i % 3 == 2 ? scan - 32 : scan >= 32 ? scan - 64 : scan, 7);
        w.append(s.x, s.y);
    }
    int3 before = 0;
    for (uint i = 0; i < 48; i++) {
        const int dc = short(planes[i].x & 0xffff);
        const uint2 s = symbol(dc - before[i % 3], 10);
        before[i % 3] = dc;
        w.append(s.x, s.y);
    }
    uint start[2];
    for (uint row = 0; row < 2; row++) {
        start[row] = ((w.bytes() + 1) & ~1u) + (row ? 0 : 2);
        const uint gap = start[row] * 8 - (w.index * 32 + w.fill);
        w.append(0, gap);
        for (uint i = row * 24; i < row * 24 + 24; i++) {
            const uint bits = planes[i].y;
            for (uint at = 0; at < bits; at += 32) w.append(symbols[i * WORDS + at / 32], min(32u, bits - at));
        }
    }
    const uint length = (w.bytes() + 1) & ~1u;
    if (length > SLOT) { atomic_store_explicit(&result.error, 1, memory_order_relaxed); return; }
    if (w.fill) w.out[w.index] = w.held;
    w.out[0] = 0x2801 | (strip % COLS * 64) << 16;
    w.out[1] = strip / COLS * 16;
    w.out[2] = start[0] << 16;
    w.out[3] = start[1];
    lengths[strip] = length;
}

// Charge whole macro tiles, then lay out this row's records. One thread per strip row.
kernel void plan_row(device const uchar *changed [[buffer(0)]],
                     device uchar *debt [[buffer(1)]],
                     device const uint *lengths [[buffer(2)]],
                     device uint *offsets [[buffer(3)]],
                     device uint4 *rows [[buffer(4)]],
                     constant Params &params [[buffer(5)]],
                     uint row [[thread_position_in_grid]]) {
    const bool keyframe = params.flags & KEYFRAME;
    const uint first_row = row & ~3u;
    uint at = 0, record = 16, moved = 0, owed = 0, repeats = 0;
    for (uint tile = 0; tile < COLS; tile += 4) {
        const uint end = min(tile + 4, COLS);
        bool charge = false;
        if (!(params.flags & REPLAY)) {
            for (uint r = first_row; r < first_row + 4; r++)
                for (uint c = tile; c < end; c++) {
                    const bool hit = changed[r * COLS + c];
                    charge |= hit;
                    if (r == row) moved += hit;
                }
        }
        for (uint c = tile; c < end; c++) {
            const uint strip = row * COLS + c;
            uint left = charge ? REPEATS : debt[strip];
            if (!keyframe && !left) { offsets[strip] = NONE; continue; }
            const uint length = lengths[strip];
            if (record > 16 && record + 2 + length > STRIDE_CAP) {
                at += (record + 15) & ~15u;
                record = 16;
            }
            offsets[strip] = at + record;
            record += 2 + length;
            owed++;
            left = keyframe ? 0 : left - 1;
            debt[strip] = left;
            repeats = max(repeats, left);
        }
    }
    if (record > 16) at += (record + 15) & ~15u;
    rows[row] = uint4(at, moved, owed, repeats);
}

// Row sizes become row positions.
kernel void plan_frame(device uint4 *rows [[buffer(0)]], device Result &result [[buffer(1)]],
                       uint t [[thread_position_in_grid]]) {
    uint at = 0, moved = 0, owed = 0, repeats = 0;
    for (uint row = 0; row < ROWS; row++) {
        const uint4 r = rows[row];
        rows[row].x = at;
        at += r.x; moved += r.y; owed += r.z; repeats = max(repeats, r.w);
    }
    result.changed = moved; result.owed = owed; result.repeats = repeats; result.length = at;
}

// Record headers and padding, which need to see a whole row. All positions are even.
kernel void frame_row(device const uint *offsets [[buffer(0)]],
                      device const uint *lengths [[buffer(1)]],
                      device const uint4 *rows [[buffer(2)]],
                      device ushort *stream [[buffer(3)]],
                      constant Params &params [[buffer(4)]],
                      uint row [[thread_position_in_grid]]) {
    uint start = 0, end = 0;
    for (uint c = 0; c <= COLS; c++) {
        const uint offset = c < COLS ? offsets[row * COLS + c] : NONE;
        if (c < COLS && offset == NONE) continue;
        // A strip that does not follow the previous one directly opened a new record.
        if (end && (c == COLS || offset != end)) {
            const uint size = end - start, padding = (16 - (size & 15)) & 15;
            device ushort *h = stream + ((rows[row].x + start) >> 1);
            h[0] = 0; h[1] = size + padding - 4; h[2] = 4; h[3] = 0;
            h[4] = params.head | (row & 1) << 4; h[5] = padding; h[6] = 0; h[7] = 0;
            for (uint i = 0; i < padding; i += 2) h[(size + i) >> 1] = 0;
        }
        if (c == COLS) break;
        if (!end || offset != end) start = offset - 16;
        end = offset + 2 + lengths[row * COLS + c];
    }
}

kernel void copy_strip(device const uint *offsets [[buffer(0)]],
                       device const uint *lengths [[buffer(1)]],
                       device const uint4 *rows [[buffer(2)]],
                       device ushort *stream [[buffer(3)]],
                       device const ushort *bodies [[buffer(4)]],
                       uint strip [[threadgroup_position_in_grid]],
                       uint t [[thread_index_in_threadgroup]]) {
    const uint offset = offsets[strip];
    if (offset == NONE) return;
    device ushort *target = stream + ((rows[strip / COLS].x + offset) >> 1);
    const uint length = lengths[strip];
    if (t == 0) target[0] = length;
    device const ushort *body = bodies + strip * (SLOT / 2);
    for (uint i = t; i < length / 2; i += 32) target[1 + i] = body[i];
}
"""

private let strips = Int(OIZYS_MAX_STRIPS)
private let rowCount = 68
// The AC bands cannot all saturate at once; full-range noise peaks under this. The shader
// reports a strip that does not fit and the driver falls back to the C encoder.
private let slotBytes = 6144
// 63 AC symbols of at most 20 bits, rounded up.
private let symbolWords = 42
private let streamBytes = strips * (slotBytes + 2 + 32) + 96

private struct Params { var flags: UInt32; var head: UInt32 }
private struct Result { var changed, owed, repeats, length, error: UInt32 }

private final class GpuEncoder {
    // Each head has its own stream: USB may still be sending one while the other is encoded.
    struct Head { let hashes, changed, lengths, bodies, debt, stream: MTLBuffer }

    let queue: MTLCommandQueue
    let encodeBlock, encodeStrip, planRow, planFrame, frameRow, copyStrip: MTLComputePipelineState
    let mark, sums, planes, symbols, offsets, rows, result: MTLBuffer
    let event: MTLSharedEvent
    let device: MTLDevice
    let layout: MTLTextureDescriptor
    var heads: [Head?] = [nil, nil]
    var ticket: UInt64 = 0
    // ScreenCaptureKit cycles a few surfaces per stream; wrapping one costs more than using it.
    var textures: [IOSurfaceID: MTLTexture] = [:]

    init?() {
        guard let device = MTLCreateSystemDefaultDevice(), device.hasUnifiedMemory,
              let queue = device.makeCommandQueue(maxCommandBufferCount: 4),
              let event = device.makeSharedEvent(),
              let library = try? device.makeLibrary(source: shaderSource, options: nil)
        else { return nil }
        func pipeline(_ name: String) -> MTLComputePipelineState? {
            library.makeFunction(name: name).flatMap { try? device.makeComputePipelineState(function: $0) }
        }
        func shared(_ length: Int) -> MTLBuffer? {
            device.makeBuffer(length: length, options: .storageModeShared)
        }
        guard let encodeBlock = pipeline("encode_block"),
              let encodeStrip = pipeline("encode_strip"), let planRow = pipeline("plan_row"),
              let planFrame = pipeline("plan_frame"), let frameRow = pipeline("frame_row"),
              let copyStrip = pipeline("copy_strip"),
              copyStrip.maxTotalThreadsPerThreadgroup >= 32,
              let mark = shared(strips),
              let sums = device.makeBuffer(length: strips * 16 * 8, options: .storageModePrivate),
              let planes = device.makeBuffer(length: strips * 48 * 8, options: .storageModePrivate),
              let symbols = device.makeBuffer(length: strips * 48 * symbolWords * 4, options: .storageModePrivate),
              let offsets = shared(strips * 4),
              let rows = shared(rowCount * 16),
              let result = shared(MemoryLayout<Result>.size) else { return nil }
        self.device = device; self.queue = queue; self.event = event
        self.encodeBlock = encodeBlock; self.encodeStrip = encodeStrip; self.planRow = planRow; self.planFrame = planFrame
        self.frameRow = frameRow; self.copyStrip = copyStrip
        self.mark = mark; self.sums = sums; self.planes = planes; self.symbols = symbols
        self.offsets = offsets; self.rows = rows
        self.result = result
        layout = .texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 1920, height: 1080, mipmapped: false)
        layout.usage = .shaderRead
        layout.storageMode = .shared
    }

    func state(_ head: Int) -> Head? {
        if let existing = heads[head] { return existing }
        func zeroed(_ length: Int) -> MTLBuffer? {
            guard let buffer = device.makeBuffer(length: length, options: .storageModeShared) else { return nil }
            memset(buffer.contents(), 0, length)
            return buffer
        }
        guard let hashes = zeroed(strips * 8), let changed = zeroed(strips), let lengths = zeroed(strips * 4),
              let bodies = device.makeBuffer(length: strips * slotBytes, options: .storageModeShared),
              let debt = zeroed(strips),
              let stream = device.makeBuffer(length: streamBytes, options: .storageModeShared) else { return nil }
        heads[head] = Head(hashes: hashes, changed: changed, lengths: lengths, bodies: bodies, debt: debt, stream: stream)
        return heads[head]
    }

    func texture(_ surface: IOSurfaceRef) -> MTLTexture? {
        let id = IOSurfaceGetID(surface)
        if let known = textures[id] { return known }
        guard IOSurfaceGetWidth(surface) == 1920, IOSurfaceGetHeight(surface) == 1080,
              let made = device.makeTexture(descriptor: layout, iosurface: surface, plane: 0) else { return nil }
        if textures.count >= 16 { textures.removeAll() }
        textures[id] = made
        return made
    }

    func encode(_ head: Int, _ surface: IOSurfaceRef?, _ marks: UnsafePointer<UInt8>?, _ flags: UInt32,
                _ lut: UnsafeRawPointer?) -> Result? {
        guard let head8 = state(head), let commands = queue.makeCommandBufferWithUnretainedReferences(),
              let pass = commands.makeComputeCommandEncoder() else { return nil }
        let output = result.contents().assumingMemoryBound(to: Result.self)
        output.pointee = Result(changed: 0, owed: 0, repeats: 0, length: 0, error: 0)
        // 4 and 8 are REPLAY and USE_LUT in the shader.
        var params = Params(flags: flags | (surface == nil ? 4 : 0) | (lut == nil ? 0 : 8), head: UInt32(head))
        let one = MTLSize(width: 1, height: 1, depth: 1)
        let rowGroup = MTLSize(width: 32, height: 1, depth: 1)
        func bind(_ pipeline: MTLComputePipelineState, _ buffers: [MTLBuffer]) {
            pass.setComputePipelineState(pipeline)
            for (index, buffer) in buffers.enumerated() { pass.setBuffer(buffer, offset: 0, index: index) }
            pass.setBytes(&params, length: MemoryLayout<Params>.size, index: buffers.count)
        }
        if let surface {
            guard let marks, let source = texture(surface) else { pass.endEncoding(); return nil }
            memcpy(mark.contents(), marks, strips)
            pass.setComputePipelineState(encodeBlock)
            pass.setTexture(source, index: 0)
            pass.setBuffer(mark, offset: 0, index: 0)
            if let lut { pass.setBytes(lut, length: 768, index: 1) }
            else { var none: UInt32 = 0; pass.setBytes(&none, length: 4, index: 1) }
            pass.setBytes(&params, length: MemoryLayout<Params>.size, index: 2)
            pass.setBuffer(sums, offset: 0, index: 3)
            pass.setBuffer(planes, offset: 0, index: 4)
            pass.setBuffer(symbols, offset: 0, index: 5)
            pass.dispatchThreads(MTLSize(width: 240, height: 136, depth: 1),
                                 threadsPerThreadgroup: MTLSize(width: 8, height: 4, depth: 1))
            bind(encodeStrip, [mark, head8.hashes, head8.changed, head8.lengths, head8.bodies,
                               sums, planes, symbols, result])
            pass.dispatchThreads(MTLSize(width: strips, height: 1, depth: 1), threadsPerThreadgroup: rowGroup)
        }
        let rowGrid = MTLSize(width: rowCount, height: 1, depth: 1)
        bind(planRow, [head8.changed, head8.debt, head8.lengths, offsets, rows])
        pass.dispatchThreads(rowGrid, threadsPerThreadgroup: rowGroup)
        bind(planFrame, [rows, result])
        pass.dispatchThreads(one, threadsPerThreadgroup: one)
        bind(frameRow, [offsets, head8.lengths, rows, head8.stream])
        pass.dispatchThreads(rowGrid, threadsPerThreadgroup: rowGroup)
        bind(copyStrip, [offsets, head8.lengths, rows, head8.stream, head8.bodies])
        pass.dispatchThreadgroups(MTLSize(width: strips, height: 1, depth: 1), threadsPerThreadgroup: rowGroup)
        pass.endEncoding()
        ticket += 1
        commands.encodeSignalEvent(event, value: ticket)
        commands.commit()
        // The same queue polls the dock, which drops the link after a second of silence, so
        // a stuck GPU has to turn into a fallback well before that.
        guard event.wait(untilSignaledValue: ticket, timeoutMS: 250), output.pointee.error == 0 else { return nil }
        return output.pointee
    }
}

// Public so the test library exports them.
@_cdecl("oizys_gpu_create")
public func gpuCreate() -> UnsafeMutableRawPointer? {
    autoreleasepool { GpuEncoder().map { Unmanaged.passRetained($0).toOpaque() } }
}

@_cdecl("oizys_gpu_destroy")
public func gpuDestroy(_ raw: UnsafeMutableRawPointer?) {
    if let raw { Unmanaged<GpuEncoder>.fromOpaque(raw).release() }
}

@_cdecl("oizys_gpu_encode")
public func gpuEncode(_ raw: UnsafeMutableRawPointer?, _ head: UInt8, _ surface: IOSurfaceRef?,
               _ mark: UnsafePointer<UInt8>?, _ flags: UInt32, _ lut: UnsafeRawPointer?,
               _ out: UnsafeMutableRawPointer?) -> Int32 {
    guard let raw, let out, head < 2 else { return -1 }
    let gpu = Unmanaged<GpuEncoder>.fromOpaque(raw).takeUnretainedValue()
    return autoreleasepool {
        guard let frame = gpu.encode(Int(head), surface, mark, flags, lut), let state = gpu.heads[Int(head)] else { return -1 }
        out.assumingMemoryBound(to: OizysGpuFrame.self).pointee = OizysGpuFrame(
            changed: frame.changed, owed: frame.owed, repeats_left: frame.repeats, length: frame.length,
            bytes: state.stream.contents().assumingMemoryBound(to: UInt8.self))
        return 0
    }
}
