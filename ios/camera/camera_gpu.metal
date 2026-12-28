/*
 * See camera_gpu.h. One thread makes 4x2 pixels, written as a whole 32-bit word of each luma line and one of chroma. Everything is
 * read through textures: the a6xx reads those through a cache next to its shader cores, storage buffers it does not.
 */
#ifndef METAL_TEST
#include <metal_stdlib>
using namespace metal;
#endif
#include "camera_gpu_shared.h"

/* one line's part of a cell: two 10-bit values above black of the four pixels in five bytes, pixels o and o + 1 */
static inline int2 pair(texture2d<uint> raw, uint stride, uint line, uint group, uint o)
{
	uint x = (line % FRAME_LINES) * (stride >> 2) + (group >> 2), y = line / FRAME_LINES, s = (group & 3) * 8;
	uint a = raw.read(uint2(x, y)).x, b = raw.read(uint2(x + 1, y)).x;
	uint four = s == 0 ? a : a >> s | b << (32 - s), low = b >> s & 255;

	return int2(max((int)((four >> (o * 8) & 255) << 2 | (low >> (o * 2) & 3)) - 64, 0),
	    max((int)((four >> (o * 8 + 8) & 255) << 2 | (low >> (o * 2 + 2) & 3)) - 64, 0));
}

/* cell (cx, cy): red, the sum of its two greens, blue, above black */
static inline float3 cell(texture2d<uint> raw, constant picture_params &p, uint cx, uint cy)
{
	uint group = (cx >> 1) * 5, o = (cx & 1) * 2;
	int2 l0 = pair(raw, p.stride, cy * 2, group, o), l1 = pair(raw, p.stride, cy * 2 + 1, group, o);
	int2 lr = p.r < 2 ? l0 : l1, lb = p.b < 2 ? l0 : l1;
	int r = (p.r & 1) == 0 ? lr.x : lr.y, b = (p.b & 1) == 0 ? lb.x : lb.y;

	return float3((float)r, (float)(l0.x + l0.y + l1.x + l1.y - r - b), (float)b);
}

static inline int gamma_at(texture2d<uint> gamma, float v)
{
	uint i = (uint)clamp((int)(v + 0.5f), 0, GAMMA_SIZE - 1);

	return (int)gamma.read(uint2(i % GAMMA_WIDTH, i / GAMMA_WIDTH)).x;
}

/* a pixel of the picture as 8-bit R, G, B: pixel() of camera_isp.c, its pull toward white where green nears its top included */
static inline int3 picture_rgb(texture2d<uint> raw, texture2d<uint> gamma, constant picture_params &p, uint x, uint y)
{
	float3 c;

	if (p.turned != 0) {
		x = p.width - 1 - x;
		y = p.height - 1 - y;
	}
	if (p.scaled == 0) {
		c = cell(raw, p, p.x0 + (x * ((p.cw << 16) / p.width) >> 16), p.y0 + y * p.ch / p.height);
	} else {
		float fx = max(((float)x + 0.5f) * (float)p.cw / (float)p.width - 0.5f, 0.0f);
		float fy = max(((float)y + 0.5f) * (float)p.ch / (float)p.height - 0.5f, 0.0f);
		uint cx = min((uint)fx, p.cw - 1), cy = min((uint)fy, p.ch - 1), cx1 = min(cx + 1, p.cw - 1), cy1 = min(cy + 1, p.ch - 1);
		float tx = fx - (float)cx, ty = fy - (float)cy;

		c = (cell(raw, p, p.x0 + cx, p.y0 + cy) * (1.0f - tx) + cell(raw, p, p.x0 + cx1, p.y0 + cy) * tx) * (1.0f - ty) +
		    (cell(raw, p, p.x0 + cx, p.y0 + cy1) * (1.0f - tx) + cell(raw, p, p.x0 + cx1, p.y0 + cy1) * tx) * ty;
	}
	float r = c.x, g = c.y * 0.5f, b = c.z;

	if (g > 820.0f) {
		float t = min((g - 820.0f) / 139.0f, 1.0f), white_r = g * p.mg / p.mr, white_b = g * p.mg / p.mb;

		r = r < white_r ? r + t * (white_r - r) : r;
		b = b < white_b ? b + t * (white_b - b) : b;
	}
	return int3(gamma_at(gamma, r * p.mr), gamma_at(gamma, g * p.mg), gamma_at(gamma, b * p.mb));
}

/* BT.601, as nv12_pair() of camera_isp.c */
static inline uint luma(int3 c, uint video)
{
	return video != 0 ? (uint)(16829 * c.x + 33039 * c.y + 6416 * c.z + (16 << 16) + 32768) >> 16 :
	    (uint)(19595 * c.x + 38470 * c.y + 7471 * c.z + 32768) >> 16;
}

/* Cb and Cr of the sum of four pixels, as the two low bytes */
static inline uint chroma(int3 s, uint video)
{
	int cb = video != 0 ? -9714 * s.x - 19070 * s.y + 28784 * s.z : -11058 * s.x - 21710 * s.y + 32768 * s.z;
	int cr = video != 0 ? 28784 * s.x - 24103 * s.y - 4681 * s.z : 32768 * s.x - 27439 * s.y - 5329 * s.z;

	cb = clamp((cb + (128 << 18) + (1 << 17) - 1) >> 18, 0, 255);
	cr = clamp((cr + (128 << 18) + (1 << 17) - 1) >> 18, 0, 255);
	return (uint)cb | (uint)cr << 8;
}

kernel void sweet_picture(texture2d<uint> raw [[texture(0)]], texture2d<uint> gamma [[texture(1)]], device uint *to [[buffer(0)]],
    constant picture_params &p [[buffer(1)]], uint2 at [[thread_position_in_grid]])
{
	uint x = at.x * 4, y = at.y * 2, y0 = 0, y1 = 0, uv = 0;

	if (x >= p.width || y >= p.height) {
		return;
	}
	for (uint i = 0; i < 4; i += 2) {
		int3 a = picture_rgb(raw, gamma, p, x + i, y), b = picture_rgb(raw, gamma, p, x + i + 1, y);
		int3 c = picture_rgb(raw, gamma, p, x + i, y + 1), d = picture_rgb(raw, gamma, p, x + i + 1, y + 1);

		y0 |= (luma(a, p.video) | luma(b, p.video) << 8) << (i * 8);
		y1 |= (luma(c, p.video) | luma(d, p.video) << 8) << (i * 8);
		uv |= chroma(a + b + c + d, p.video) << (i * 8);
	}
	to[(p.y + y * p.y_row + x) >> 2] = y0;
	to[(p.y + (y + 1) * p.y_row + x) >> 2] = y1;
	to[(p.uv + at.y * p.uv_row + x) >> 2] = uv;
}

/* down the preview: along the picture; across it: up the picture (down it for the front camera) */
kernel void sweet_turn(texture2d<float> from_y [[texture(0)]], texture2d<float> from_uv [[texture(1)]], device uint *to [[buffer(0)]],
    constant turn_params &p [[buffer(1)]], uint2 at [[thread_position_in_grid]])
{
	constexpr sampler smooth(coord::normalized, address::clamp_to_edge, filter::linear);
	uint x = at.x * 4, y = at.y * 2, uv = 0;

	if (x >= p.dw || y >= p.dh) {
		return;
	}
	for (uint j = 0; j < 2; j++) {
		uint word = 0;

		for (uint i = 0; i < 4; i++) {
			uint across = p.front != 0 ? x + i : p.dw - 1 - x - i;
			float2 at_y = float2(p.x0 + ((float)(y + j) + 0.5f) * p.along, p.y0 + ((float)across + 0.5f) * p.across);

			word |= (uint)(from_y.sample(smooth, at_y, level(0.0f)).x * 255.0f + 0.5f) << (i * 8);
		}
		to[(p.to_y + (y + j) * p.to_y_row + x) >> 2] = word;
	}
	for (uint i = 0; i < 2; i++) {
		uint across = p.front != 0 ? at.x * 2 + i : p.dw / 2 - 1 - at.x * 2 - i;
		float2 at_uv = float2(p.x0 + ((float)at.y + 0.5f) * 2.0f * p.along, p.y0 + ((float)across + 0.5f) * 2.0f * p.across);
		float4 c = from_uv.sample(smooth, at_uv, level(0.0f));

		uv |= ((uint)(c.x * 255.0f + 0.5f) | (uint)(c.y * 255.0f + 0.5f) << 8) << (i * 16);
	}
	to[(p.to_uv + at.y * p.to_uv_row + x) >> 2] = uv;
}
