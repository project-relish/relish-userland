// kernels for cstest.m: each one's result is worked out again on the CPU there. Copyright 2026 Project Relish. MIT
#include <metal_stdlib>
using namespace metal;

constant uint scale [[function_constant(0)]];
constant bool twice [[function_constant(1)]];

struct Ids { uint grid[3], local[3], group[3], size[3], groups[3], threads[3], index, full; };
kernel void ids(device Ids *out [[buffer(3)]], constant uint2 &stride [[buffer(7)]], uint3 g [[thread_position_in_grid]],
                uint3 l [[thread_position_in_threadgroup]], uint3 tg [[threadgroup_position_in_grid]], uint3 s [[threads_per_threadgroup]],
                uint3 n [[threadgroups_per_grid]], uint3 t [[threads_per_grid]], uint i [[thread_index_in_threadgroup]],
                uint3 f [[dispatch_threads_per_threadgroup]])
{
	device Ids &o = out[g.x + g.y * stride.x + g.z * stride.y];
	for (int k = 0; k < 3; k++) {
		o.grid[k] = g[k]; o.local[k] = l[k]; o.group[k] = tg[k]; o.size[k] = s[k]; o.groups[k] = n[k]; o.threads[k] = t[k];
	}
	o.index = i; o.full = f.x | f.y << 8 | f.z << 16;
}

// offsets that are not whole descriptors, narrow types, function constants
struct Mixed { half a; ushort b; float4 c; uchar d[4]; };
kernel void mixed(constant Mixed &m [[buffer(0)]], device const ushort *in [[buffer(1)]], device float *out [[buffer(2)]], uint i [[thread_position_in_grid]])
{
	float v = float(in[i]) * float(m.a) + float(m.b) + m.c[i & 3] + float(m.d[i & 3]);
	out[i] = (twice ? 2.0f : 1.0f) * v * float(scale);
}

// threadgroup memory of both kinds behind barriers: every thread sums what the whole group wrote
kernel void groupsum(device uint *out [[buffer(0)]], threadgroup uint *arg [[threadgroup(0)]], uint i [[thread_index_in_threadgroup]],
                     uint g [[threadgroup_position_in_grid]], uint n [[threads_per_threadgroup]])
{
	threadgroup uint own[256];
	own[i] = i + g; arg[i] = i * 3;
	threadgroup_barrier(mem_flags::mem_threadgroup);
	uint s = 0;
	for (uint k = 0; k < n; k++)
		s += own[k] + arg[k];
	out[g * n + i] = s;
}

kernel void count(device atomic_uint *c [[buffer(0)]], device atomic_int *m [[buffer(1)]], uint i [[thread_position_in_grid]])
{
	atomic_fetch_add_explicit(&c[i % 7], 1, memory_order_relaxed);
	atomic_fetch_max_explicit(m, int(i * 37 % 1001), memory_order_relaxed);
}

kernel void paint(texture2d<float, access::write> t [[texture(2)]], uint2 p [[thread_position_in_grid]])
{
	t.write(float4(float(p.x) / 31, float(p.y) / 31, 0.25, 0.5), p);
}
kernel void paint_slice(texture2d_array<float, access::write> t [[texture(0)]], uint3 p [[thread_position_in_grid]])
{
	t.write(float4(float(p.z + 1) / 10, float(p.x) / 31, float(p.y) / 31, 1), p.xy, p.z);
}

// the pipeline's sampler, the kernel's own (in pixels) and an unfiltered read of one texture
kernel void look(texture2d<float> t [[texture(1)]], sampler s [[sampler(2)]], device float4 *out [[buffer(4)]], uint2 p [[thread_position_in_grid]])
{
	constexpr sampler px(coord::pixel, filter::linear, address::clamp_to_edge);
	uint i = (p.x + p.y * 16) * 3;
	out[i] = t.sample(s, (float2(p) + 0.5) / 16, level(0));
	out[i + 1] = t.sample(px, float2(p) * 2 + 1);
	out[i + 2] = t.read(p);
}

// each dispatch reads what the one before it wrote
kernel void step_up(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = b[i] * 3 + i; }
kernel void step_tex(texture2d<float, access::read> a [[texture(0)]], texture2d<float, access::write> b [[texture(1)]], uint2 p [[thread_position_in_grid]])
{
	b.write(a.read(uint2(p.x, (p.y + 1) % 64)) + 0.0078125, p);
}

struct Simd { uint width, lane, sum, before; };
kernel void simd_lanes(device Simd *out [[buffer(0)]], uint i [[thread_index_in_threadgroup]], uint w [[threads_per_simdgroup]], uint l [[thread_index_in_simdgroup]])
{
	out[i] = Simd { w, l, simd_sum(1u), simd_prefix_exclusive_sum(1u) };
}

// a table on the stack, indexed by data
kernel void table(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]])
{
	uint t[16];
	for (uint k = 0; k < 16; k++)
		t[k] = k * k + i;
	for (uint k = 0; k < 8; k++)
		t[(in[i] >> (4 * k)) & 15] += k;
	uint h = 0;
	for (uint k = 0; k < 16; k++)
		h = h * 31 + t[k];
	out[i] = h;
}

// imageblocks: a group's pixels, written by its threads and copied to a texture by one of them
struct Px { half4 c; };
kernel void ib_whole(imageblock<Px, imageblock_layout_explicit> b, texture2d<half, access::write> t [[texture(1)]],
                     ushort2 l [[thread_position_in_threadgroup]], ushort2 g [[thread_position_in_grid]])
{
	b.data(l)->c = half4(g.x, g.y, g.x ^ g.y, 1);
	threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
	if (all(l == 0))
		t.write(b.slice(b.data(l)->c), g);
}
#ifndef NO_SIZED_SLICE
// a block twice as wide and high as the group (setImageblockWidth:height:), copied whole and in part
struct Yuv { half y; half2 uv; };
kernel void ib_yuv(imageblock<Yuv, imageblock_layout_explicit> b, texture2d<half, access::write> ty [[texture(0)]], texture2d<half, access::write> tuv [[texture(1)]],
                   ushort2 l [[thread_position_in_threadgroup]], ushort2 g [[thread_position_in_grid]], ushort2 n [[threads_per_threadgroup]])
{
	for (ushort k = 0; k < 4; k++) {
		ushort2 o = ushort2(k & 1, k >> 1);
		b.data(l * 2 + o)->y = half((g.x * 2 + o.x) * 3 + (g.y * 2 + o.y));
	}
	b.data(l)->uv = half2(g.x + 0.5h, g.y + 0.25h);
	threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
	if (all(l == 0)) {
		ty.write(b.slice(b.data(l)->y, n * 2), g * 2);
		tuv.write(b.slice(b.data(l)->uv, n), g);
	}
}
#endif
// the same block written and copied several times
kernel void ib_layers(imageblock<Px, imageblock_layout_explicit> b, texture2d_array<half, access::write> t [[texture(0)]],
                      ushort2 l [[thread_position_in_threadgroup]], ushort2 g [[thread_position_in_grid]])
{
	b.data(l)->c = half4(g.x, g.y, 0, 1);
	for (ushort k = 0; k < t.get_array_size(); k++) {
		b.data(l)->c.z = g.x * 2 + k;
		threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
		if (all(l == 0))
			t.write(b.slice(b.data(l)->c), g, k);
		threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
		b.data(l)->c.y += 1;
	}
}
kernel void pack10(device const float4 *in [[buffer(0)]], device uint *out [[buffer(1)]], device float4 *back [[buffer(2)]], uint i [[thread_position_in_grid]])
{
	out[i] = pack_float_to_unorm10a2(in[i]);
	back[i] = unpack_unorm10a2_to_float(out[i]);
}

// textures and samplers chosen at run time: from an array, by a condition, round a loop
kernel void pick(array<texture2d<float>, 5> in [[texture(0)]], texture2d<float> other [[texture(7)]], array<texture2d<float, access::write>, 3> to [[texture(9)]],
                 sampler edge [[sampler(0)]], sampler wrap [[sampler(3)]], device const uint *which [[buffer(0)]], device float4 *out [[buffer(1)]], uint2 p [[thread_position_in_grid]])
{
	uint i = p.x + p.y * 16, w = which[i];
	float2 uv = (float2(p) + 0.5) / 16 + 1;
	texture2d<float> t = w & 1 ? other : in[2];
	sampler s = w & 2 ? edge : wrap;
	float sum = 0;
	for (uint k = 0; k <= w % 5; k++)
		sum += in[k].read(p).x;
	out[i] = float4(in[w % 5].read(p).x, t.sample(s, uv, level(0)).x, sum, float(in[(w >> 3) % 5].get_width()));
	to[w % 3].write(float4(float(w % 3) + 1), p);
}

// 18 textures: more than the 16 most drivers stop at
kernel void many(array<texture2d<float>, 18> in [[texture(0)]], device float4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]])
{
	float a = 0, b = 0;
	for (uint k = 0; k < 16; k++)
		a += in[k].read(p).x;
	b = in[16].read(p).x + in[17].read(p).y * 16;
	out[p.x + p.y * 8] = float4(a, b, median3(in[1].read(p).x, in[0].read(p).x, in[2].read(p).x), 1);
}
