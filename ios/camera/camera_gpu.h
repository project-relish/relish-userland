/*
 * The moving picture on the GPU (camera_gpu.m, camera_gpu.metal): the sensor's frame to the NV12 pictures the graph asks for (what
 * isp_render_nv12 and isp_render_nv12_from_cells do on the processors) and to the preview's, turned to the screen, all in one go;
 * the caller reads the next frame meanwhile.
 */
#ifndef CAMERA_GPU_H
#define CAMERA_GPU_H

#include <CoreVideo/CoreVideo.h>
#include "camera_isp.h"

#define SWEET_GPU_FRAMES        3       /* one being read from the kernel, two on the GPU */
#define SWEET_GPU_PICTURES      2

struct sweet_gpu_work {
	unsigned pictures;
	CVPixelBufferRef to[SWEET_GPU_PICTURES];        /* locked by the caller until the job is done */
	bool rough[SWEET_GPU_PICTURES];                 /* a cell a pixel even where there are fewer cells: a picture nobody sees */
	CVPixelBufferRef preview;                       /* or NULL: the middle of to[0], a quarter turn clockwise, over all of it */
	bool front;                                     /* (the front camera's: mirrored as well) */
};

/* memory for frame `which` (its header and lines) that the GPU can read; NULL: none. header, lines: how the kernel fills it */
void *sweet_gpu_frame_alloc(unsigned which, const struct hakios_camera_frame *f);
void sweet_gpu_frame_free(unsigned which);
/* the work given to the GPU: a job for sweet_gpu_end; NULL: not taken (no GPU, a frame or buffer it does not take, lens shading or
 * a colour matrix), and the caller draws it itself */
void *sweet_gpu_begin(const struct isp *isp, const struct hakios_camera_frame *f, unsigned which, const struct sweet_gpu_work *work);
/* waits for it: true, drawn (the preview, if there was one, too) */
bool sweet_gpu_end(void *job);

/* the preview's picture for the hook that gives it out (capture_hooks.c): the newest not taken yet, NULL if there is none of this
 * size; asked for once, one is made with every frame (camera_device.c) */
CVPixelBufferRef sweet_camera_take_preview(size_t width, size_t height, OSType format);

/* capture_hooks.c: the session that runs is the "Back Triple Camera"'s: the back stream's zoom counts from the ultra-wide */
extern volatile bool sweet_combined_camera;

#endif
