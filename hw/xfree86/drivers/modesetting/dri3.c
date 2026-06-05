/*
 * Copyright 2024 Contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#ifdef HAVE_DIX_CONFIG_H
#include "dix-config.h"
#endif

#ifdef DRI3

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xf86.h>
#include <xf86drm.h>

#include "dri3.h"
#include "driver.h"

/*
 * ms_dri3_open_client — DRI3Open handler.
 *
 * Derives the render node path from the display fd (card0), opens it, and
 * returns the fd to the client.  This is the only callback glxinfo/glxgears
 * need in order to select the correct Mesa driver (zink->Venus) via DRI3.
 */
static int ms_dri3_open_client(ClientPtr client, ScreenPtr screen,
                               RRProviderPtr provider, int *fdp) {
  ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
  modesettingPtr ms = modesettingPTR(scrn);
  char *render_node;
  int fd;

  render_node = drmGetRenderDeviceNameFromFd(ms->fd);
  if (!render_node) {
    xf86DrvMsg(scrn->scrnIndex, X_ERROR,
               "DRI3: failed to get render node from display fd\n");
    return BadAlloc;
  }

  fd = open(render_node, O_RDWR | O_CLOEXEC);
  free(render_node);

  if (fd < 0) {
    xf86DrvMsg(scrn->scrnIndex, X_ERROR,
               "DRI3: failed to open render node: %s\n", strerror(errno));
    return BadAlloc;
  }

  *fdp = fd;
  return Success;
}

/*
 * ms_dri3_pixmap_from_fds — DRI3PixmapFromBuffers handler.
 *
 * Called when a client (e.g. glxgears via Mesa Present) sends a rendered
 * frame as a SHM fd to the server.  Venus exports memory as anonymous POSIX
 * SHM (not DMA-BUF), so the fd contains raw pixel rows.
 *
 * With AccelMethod=exa the modesetting driver uses a shadow framebuffer, so
 * all pixmaps are CPU-accessible (devPrivate.ptr is valid).  We mmap the SHM
 * fd and memcpy the rows in.
 */
static PixmapPtr ms_dri3_pixmap_from_fds(ScreenPtr screen, CARD8 num_fds,
                                         const int *fds, CARD16 width,
                                         CARD16 height, const CARD32 *strides,
                                         const CARD32 *offsets, CARD8 depth,
                                         CARD8 bpp, CARD64 modifier) {
  PixmapPtr pixmap;
  void *src;
  CARD16 y;
  size_t src_size;
  int dst_stride;

  if (num_fds < 1 || fds[0] < 0)
    return NULL;

  pixmap = screen->CreatePixmap(screen, width, height, depth,
                                CREATE_PIXMAP_USAGE_BACKING_PIXMAP);
  if (!pixmap)
    return NULL;

  dst_stride = pixmap->devKind;

  /* Map the entire SHM region covering all rows */
  src_size = (size_t)strides[0] * height + offsets[0];
  src = mmap(NULL, src_size, PROT_READ, MAP_SHARED, fds[0], 0);
  if (src == MAP_FAILED) {
    screen->DestroyPixmap(pixmap);
    return NULL;
  }

  /* Copy row by row, handling differing strides */
  for (y = 0; y < height; y++) {
    const uint8_t *src_row =
        (const uint8_t *)src + offsets[0] + (size_t)strides[0] * y;
    uint8_t *dst_row =
        (uint8_t *)pixmap->devPrivate.ptr + (size_t)dst_stride * y;
    memcpy(dst_row, src_row, (size_t)(bpp / 8) * width);
  }

  munmap(src, src_size);
  return pixmap;
}

/*
 * ms_dri3_fds_from_pixmap — DRI3BuffersFromPixmap handler.
 *
 * Called when the server needs to share a pixmap with a client as a buffer
 * fd.  We export the pixmap pixels as an anonymous memfd.
 */
static int ms_dri3_fds_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, int *fds,
                                   uint32_t *strides, uint32_t *offsets,
                                   uint64_t *modifier) {
  int fd;
  void *dst;
  size_t size;
  CARD16 height = pixmap->drawable.height;
  CARD16 width = pixmap->drawable.width;
  int src_stride = pixmap->devKind;

  size = (size_t)src_stride * height;

  fd = memfd_create("ms_dri3_pixmap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0)
    return 0;

  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return 0;
  }

  dst = mmap(NULL, size, PROT_WRITE, MAP_SHARED, fd, 0);
  if (dst == MAP_FAILED) {
    close(fd);
    return 0;
  }

  memcpy(dst, pixmap->devPrivate.ptr, size);
  munmap(dst, size);

  fds[0] = fd;
  strides[0] = (uint32_t)src_stride;
  offsets[0] = 0;
  *modifier = DRM_FORMAT_MOD_INVALID;

  return 1;
}

static const dri3_screen_info_rec ms_dri3_screen_info = {
    .version = DRI3_SCREEN_INFO_VERSION,
    .open = NULL,
    .open_client = ms_dri3_open_client,
    .pixmap_from_fd = NULL,
    .fd_from_pixmap = NULL,
    .pixmap_from_fds = ms_dri3_pixmap_from_fds,
    .fds_from_pixmap = ms_dri3_fds_from_pixmap,
    .get_formats = NULL,
    .get_modifiers = NULL,
    .get_drawable_modifiers = NULL,
};

Bool ms_dri3_screen_init(ScreenPtr pScreen) {
  return dri3_screen_init(pScreen, &ms_dri3_screen_info);
}

#endif /* DRI3 */
