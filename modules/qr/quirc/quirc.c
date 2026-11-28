/* quirc -- QR-code recognition library
 * Copyright (C) 2010-2012 Daniel Beer <dlbeer@gmail.com>
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <stdlib.h>
#include <string.h>
#include "quirc_internal.h"

const char *quirc_version(void)
{
	return "1.0";
}

/* MESHPUNK: malloc / calloc / free in this file are QUIRC_MALLOC /
 * QUIRC_CALLOC / QUIRC_FREE (quirc_internal.h). */

struct quirc *quirc_new(void)
{
	struct quirc *q = QUIRC_MALLOC(sizeof(*q));

	if (!q)
		return NULL;

	memset(q, 0, sizeof(*q));
	return q;
}

void quirc_destroy(struct quirc *q)
{
	/* MESHPUNK: an attached image is the caller's */
	if (!q->image_attached)
		QUIRC_FREE(q->image);
	/* q->pixels may alias q->image when their type representation is of the
	   same size, so we need to be careful here to avoid a double free */
	if (!QUIRC_PIXEL_ALIAS_IMAGE)
		QUIRC_FREE(q->pixels);
	QUIRC_FREE(q->flood_fill_vars);
	QUIRC_FREE(q);
}

int quirc_resize(struct quirc *q, int w, int h)
{
	uint8_t		*image  = NULL;
	quirc_pixel_t	*pixels = NULL;
	size_t num_vars;
	size_t vars_byte_size;
	struct quirc_flood_fill_vars *vars = NULL;

	/*
	 * XXX: w and h should be size_t (or at least unsigned) as negatives
	 * values would not make much sense. The downside is that it would break
	 * both the API and ABI. Thus, at the moment, let's just do a sanity
	 * check.
	 */
	if (w < 0 || h < 0)
		goto fail;

	/*
	 * alloc a new buffer for q->image. We avoid realloc(3) because we want
	 * on failure to be leave `q` in a consistant, unmodified state.
	 */
	image = QUIRC_CALLOC(w, h);
	if (!image)
		goto fail;

	/* compute the "old" (i.e. currently allocated) and the "new"
	   (i.e. requested) image dimensions. Cast to size_t *before*
	   multiplying: w, h and q->w, q->h are int, so "w * h" would
	   otherwise be evaluated in (signed) int arithmetic and can
	   overflow for large-but-valid dimensions (e.g. 50000x50000),
	   corrupting the memcpy() bound below via a bogus wrapped
	   value instead of failing safely. */
	size_t olddim = quirc_pixel_count(q);
	size_t newdim = quirc_image_size(w, h);
	size_t min = (olddim < newdim ? olddim : newdim);

	/*
	 * copy the data into the new buffer, avoiding (a) to read beyond the
	 * old buffer when the new size is greater and (b) to write beyond the
	 * new buffer when the new size is smaller, hence the min computation.
	 */
	if (min > 0)
		(void)memcpy(image, q->image, min);

	/* alloc a new buffer for q->pixels if needed */
	if (!QUIRC_PIXEL_ALIAS_IMAGE) {
		pixels = QUIRC_CALLOC(newdim, sizeof(quirc_pixel_t));
		if (!pixels)
			goto fail;
	}

	/*
	 * alloc the work area for the flood filling logic.
	 *
	 * the size was chosen with the following assumptions and observations:
	 *
	 * - rings are the regions which requires the biggest work area.
	 * - they consumes the most when they are rotated by about 45 degree.
	 *   in that case, the necessary depth is about (2 * height_of_the_ring).
	 * - the maximum height of rings would be about 1/3 of the image height.
	 */

	if ((size_t)h * 2 / 2 != h) {
		goto fail; /* size_t overflow */
	}
	num_vars = (size_t)h * 2 / 3;
	if (num_vars == 0) {
		num_vars = 1;
	}

	vars_byte_size = sizeof(*vars) * num_vars;
	if (vars_byte_size / sizeof(*vars) != num_vars) {
		goto fail; /* size_t overflow */
	}
	vars = QUIRC_MALLOC(vars_byte_size);
	if (!vars)
		goto fail;

	/* alloc succeeded, update `q` with the new size and buffers */
	q->w = w;
	q->h = h;
	/* MESHPUNK: an attached image is the caller's */
	if (!q->image_attached)
		QUIRC_FREE(q->image);
	q->image_attached = 0;
	q->image = image;
	if (!QUIRC_PIXEL_ALIAS_IMAGE) {
		QUIRC_FREE(q->pixels);
		q->pixels = pixels;
	}
	QUIRC_FREE(q->flood_fill_vars);
	q->flood_fill_vars = vars;
	q->num_flood_fill_vars = num_vars;

	return 0;
	/* NOTREACHED */
fail:
	QUIRC_FREE(image);
	QUIRC_FREE(pixels);
	QUIRC_FREE(vars);

	return -1;
}

#if !QUIRC_PIXEL_ALIAS_IMAGE
/* MESHPUNK: scan a picture the caller holds, without a copy. `image` (w * h
 * bytes) becomes the picture of the scan in place of the buffer quirc_resize
 * allocates; the caller keeps it alive and unchanged from the quirc_begin
 * that follows to the end of quirc_end. The label and flood-fill work areas
 * are allocated again only when w or h differ from the last attach. Returns
 * 0, or -1 when they could not be allocated: q then holds no picture, and
 * the next call must be another quirc_attach. */
int quirc_attach(struct quirc *q, uint8_t *image, int w, int h)
{
	if (!image || w <= 0 || h <= 0)
		return -1;

	if (!q->image_attached)
		QUIRC_FREE(q->image);
	q->image = NULL;
	q->image_attached = 1;

	if (w != q->w || h != q->h || !q->pixels || !q->flood_fill_vars) {
		quirc_pixel_t *pixels;
		struct quirc_flood_fill_vars *vars;
		size_t num_vars = (size_t)h * 2 / 3;

		if (num_vars == 0)
			num_vars = 1;

		QUIRC_FREE(q->pixels);
		QUIRC_FREE(q->flood_fill_vars);
		q->pixels = NULL;
		q->flood_fill_vars = NULL;
		q->num_flood_fill_vars = 0;
		q->w = 0;
		q->h = 0;

		pixels = QUIRC_CALLOC(quirc_image_size(w, h), sizeof(quirc_pixel_t));
		vars = QUIRC_MALLOC(sizeof(*vars) * num_vars);
		if (!pixels || !vars) {
			QUIRC_FREE(pixels);
			QUIRC_FREE(vars);
			return -1;
		}
		q->pixels = pixels;
		q->flood_fill_vars = vars;
		q->num_flood_fill_vars = num_vars;
		q->w = w;
		q->h = h;
	}

	q->image = image;
	return 0;
}
#endif

int quirc_count(const struct quirc *q)
{
	return q->num_grids;
}

static const char *const error_table[] = {
	[QUIRC_SUCCESS] = "Success",
	[QUIRC_ERROR_INVALID_GRID_SIZE] = "Invalid grid size",
	[QUIRC_ERROR_INVALID_VERSION] = "Invalid version",
	[QUIRC_ERROR_FORMAT_ECC] = "Format data ECC failure",
	[QUIRC_ERROR_DATA_ECC] = "ECC failure",
	[QUIRC_ERROR_UNKNOWN_DATA_TYPE] = "Unknown data type",
	[QUIRC_ERROR_DATA_OVERFLOW] = "Data overflow",
	[QUIRC_ERROR_DATA_UNDERFLOW] = "Data underflow"
};

const char *quirc_strerror(quirc_decode_error_t err)
{
	if (err >= 0 && err < sizeof(error_table) / sizeof(error_table[0]))
		return error_table[err];

	return "Unknown error";
}
