/* camera_gpu.metal's parameters, for C and Metal alike: 32-bit numbers only; offsets and rows in bytes */
#pragma once
struct picture_params {
	uint32_t stride;                /* the frame's lines */
	uint32_t x0, y0, cw, ch;        /* the cells shown */
	uint32_t width, height;
	uint32_t y, y_row, uv, uv_row;  /* the picture's planes */
	uint32_t r, b;                  /* red's and blue's places in a cell: line * 2 + column */
	uint32_t turned, video, scaled; /* scaled: more pixels than cells, blended between the four around each */
	float mr, mg, mb;               /* a value above black to a step of the gamma table */
};
struct turn_params {
	uint32_t to_y, to_y_row, to_uv, to_uv_row, dw, dh;      /* the preview's buffer */
	uint32_t front;
	float x0, y0, along, across;    /* its first pixel's place in the picture and a pixel's step down and across it: 0 to 1 */
};
/* the frame as the kernels read it: a texture of 32-bit words, 4 lines of the frame to a row (a row is a multiple of 64 bytes) */
#define FRAME_LINES     4
#define GAMMA_SIZE      4096
#define GAMMA_WIDTH     1024
