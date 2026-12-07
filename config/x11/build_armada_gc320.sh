#!/bin/sh
# Build and install xf86-video-armada (etnadrm_gpu) for CASIO EX-word DY890
# Enables Dual-GPU acceleration on Xorg 1.21 + Linux 6.12:
#   - Vivante GC320 (2D GPU): X11 2D/XRender/A8 glyphs + Hardware XVideo (mpv --vo=xv)
#   - Vivante GC600 (3D GPU): OpenGL 2.1 via DRI3 (/dev/dri/renderD128)
# Run directly on the EX-word (Alpine Linux armv7) with Wi-Fi connected.
set -eu

WORKDIR="${WORKDIR:-/tmp/armada-build}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

echo "[1/5] Installing Alpine build dependencies..."
apk add --no-progress git gcc musl-dev make pkgconfig autoconf automake libtool \
    util-macros xorg-server-dev libdrm-dev pixman-dev xorgproto python3

rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
cd "$WORKDIR"

echo "[2/5] Fetching libdrm-armada, xf86-video-armada (unstable-devel), and etna_viv..."
git clone --depth 1 https://github.com/sarnold/libdrm-armada.git
git clone --depth 1 -b unstable-devel https://github.com/VCTLabs/xf86-video-armada.git
git clone --depth 1 https://github.com/laanwj/etna_viv.git

echo "[3/5] Building and installing libdrm-armada..."
cd "$WORKDIR/libdrm-armada"
mkdir -p m4
autoreconf -fi
./configure --prefix=/usr
make -j2
make install

echo "[4/5] Patching xf86-video-armada for EX-word DY890 (panel-mipi-dbi + Linux 6.12 + musl + DRI3)..."
cd "$WORKDIR/xf86-video-armada"
python3 - <<'PY'
# 1. src/armada_module.c: add panel-mipi-dbi KMS name + musl eager dlopen weak stubs
p = "src/armada_module.c"
s = open(p).read()
s = s.replace('#define DRM_MODULE_NAMES\t"armada-drm", "imx-drm"',
              '#define DRM_MODULE_NAMES\t"panel-mipi-dbi", "armada-drm", "imx-drm"')
s += (
    "\n/* Weak stubs for musl eager dlopen() (unaccel.c in libcommon.la is unused by armada_drv.so) */\n"
    "__attribute__((weak)) void prepare_cpu_drawable(DrawablePtr pDrawable, int access) { }\n"
    "__attribute__((weak)) void finish_cpu_drawable(DrawablePtr pDrawable, int access) { }\n"
)
open(p, "w").write(s)

# 2. src/armada_drm.h: DamagePtr + BlockHandler for drmModeDirtyFB()
p = "src/armada_drm.h"
s = open(p).read()
s = s.replace('#include "xf86.h"\n#include <xf86drm.h>',
              '#include "xf86.h"\n#include "damage.h"\n#include <xf86drm.h>')
s = s.replace('\tDestroyPixmapProcPtr DestroyPixmap;\n\tdrmVersionPtr version;',
              '\tDestroyPixmapProcPtr DestroyPixmap;\n\tScreenBlockHandlerProcPtr BlockHandler;\n'
              '\tDamagePtr damage;\n\tBool dirty_enabled;\n\tdrmVersionPtr version;')
open(p, "w").write(s)

# 3. src/armada_drm.c: dispatch dirty rects via drmModeDirtyFB() + dumb-buffer cursor mmap
p = "src/armada_drm.c"
s = open(p).read()
s = s.replace(
    '\tdrm_armada_bo_subdata(drmc->cursor_data, 0,\n'
    '\t\t\t      drm->cursor_max_width *\n'
    '\t\t\t      drm->cursor_max_height * 4, image);',
    '\tstruct drm_armada_bo *bo = drmc->cursor_data;\n'
    '\tsize_t sz = drm->cursor_max_width * drm->cursor_max_height * 4;\n'
    '\tif (bo && !bo->ptr)\n\t\tdrm_armada_bo_map(bo);\n'
    '\tif (bo && bo->ptr)\n\t\tmemcpy(bo->ptr, image, sz);\n'
    '\telse\n\t\tdrm_armada_bo_subdata(bo, 0, sz, image);'
)
dirty_code = '''static void armada_drm_dispatch_dirty(ScreenPtr pScreen)
{
\tScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
\tstruct common_drm_info *drm = GET_DRM_INFO(pScrn);
\tstruct armada_drm_info *arm = GET_ARMADA_DRM_INFO(pScrn);
\tRegionPtr dirty;
\tunsigned num_cliprects, i;
\tBoxPtr rect;
\tdrmModeClip clips[64];
\tint ret;

\tif (!arm->damage || !arm->dirty_enabled || !pScrn->vtSema || !drm->fb_id)
\t\treturn;
\tdirty = DamageRegion(arm->damage);
\tnum_cliprects = RegionNumRects(dirty);
\tif (!num_cliprects)
\t\treturn;
\tif (num_cliprects > ARRAY_SIZE(clips)) {
\t\tBoxPtr ext = RegionExtents(dirty);
\t\tclips[0].x1 = ext->x1; clips[0].y1 = ext->y1;
\t\tclips[0].x2 = ext->x2; clips[0].y2 = ext->y2;
\t\tnum_cliprects = 1;
\t} else {
\t\trect = RegionRects(dirty);
\t\tfor (i = 0; i < num_cliprects; i++) {
\t\t\tclips[i].x1 = rect[i].x1; clips[i].y1 = rect[i].y1;
\t\t\tclips[i].x2 = rect[i].x2; clips[i].y2 = rect[i].y2;
\t\t}
\t}
\tret = drmModeDirtyFB(drm->fd, drm->fb_id, clips, num_cliprects);
\tif (ret == -ENOSYS || ret == -EINVAL)
\t\tarm->dirty_enabled = FALSE;
\tDamageEmpty(arm->damage);
}

static void armada_drm_BlockHandler(BLOCKHANDLER_ARGS_DECL)
{
\tSCREEN_PTR(arg);
\tScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
\tstruct armada_drm_info *arm = GET_ARMADA_DRM_INFO(pScrn);
\tpScreen->BlockHandler = arm->BlockHandler;
\tpScreen->BlockHandler(BLOCKHANDLER_ARGS);
\tarm->BlockHandler = pScreen->BlockHandler;
\tpScreen->BlockHandler = armada_drm_BlockHandler;
\tarmada_drm_dispatch_dirty(pScreen);
}

static Bool armada_drm_CloseScreen(CLOSE_SCREEN_ARGS_DECL)'''
s = s.replace('static Bool armada_drm_CloseScreen(CLOSE_SCREEN_ARGS_DECL)', dirty_code, 1)
s = s.replace(
    '\tif (arm->front_bo) {',
    '\tif (arm->damage) {\n\t\tDamageUnregister(arm->damage);\n\t\tDamageDestroy(arm->damage);\n\t\tarm->damage = NULL;\n\t}\n\tif (arm->front_bo) {',
    1
)
s = s.replace(
    '\tpScreen->DestroyPixmap = arm->DestroyPixmap;',
    '\tpScreen->BlockHandler = arm->BlockHandler;\n\tpScreen->DestroyPixmap = arm->DestroyPixmap;',
    1
)
s = s.replace(
    '\t\tarm->front_bo = NULL;\n\t}\n\treturn ret;',
    '\t\tarm->front_bo = NULL;\n'
    '\t\tif (ret && !arm->damage) {\n'
    '\t\t\tarm->damage = DamageCreate(NULL, NULL, DamageReportNone, TRUE, pScreen, pScreen);\n'
    '\t\t\tif (arm->damage) {\n'
    '\t\t\t\tDamageRegister(&pixmap->drawable, arm->damage);\n'
    '\t\t\t\tarm->dirty_enabled = TRUE;\n'
    '\t\t\t}\n'
    '\t\t}\n'
    '\t}\n\treturn ret;',
    1
)
s = s.replace(
    '\tarm->DestroyPixmap = pScreen->DestroyPixmap;\n\tpScreen->DestroyPixmap = armada_drm_DestroyPixmap;',
    '\tarm->DestroyPixmap = pScreen->DestroyPixmap;\n\tpScreen->DestroyPixmap = armada_drm_DestroyPixmap;\n'
    '\tarm->BlockHandler = pScreen->BlockHandler;\n\tpScreen->BlockHandler = armada_drm_BlockHandler;',
    1
)
open(p, "w").write(s)

# 4. etnaviv/etnadrm.c: Linux 6.12+ removed drm_driver.date (version->date == "")
p = "etnaviv/etnadrm.c"
s = open(p).read()
s = s.replace(
    'ec->api_date = atoi(version->date);',
    'ec->api_date = atoi(version->date); if (ec->api_date == 0) ec->api_date = ETNAVIV_DATE_PENGUTRONIX4;'
)
open(p, "w").write(s)

# 5. etnaviv/etnaviv.c: sync GC320 batch before drmModeDirtyFB + set ST_DMABUF on DRI3 pixmaps
p = "etnaviv/etnaviv.c"
s = open(p).read()
s = s.replace(
    '\tif (etnaviv_fence_batch_pending(&etnaviv->fence_head))\n\t\tetnaviv_commit(etnaviv, FALSE);',
    '\tif (etnaviv_fence_batch_pending(&etnaviv->fence_head))\n\t\tetnaviv_commit(etnaviv, TRUE);'
)
s = s.replace(
    '\tif (!etnaviv_pixmap_attach_dmabuf(etnaviv, pixmap, fmt, fd)) {\n\t\tetnaviv->DestroyPixmap(pixmap);\n\t\treturn NullPixmap;\n\t}',
    '\t{\n\t\tstruct etnaviv_pixmap *vpix = etnaviv_pixmap_attach_dmabuf(etnaviv, pixmap, fmt, fd);\n'
    '\t\tif (!vpix) {\n\t\t\tetnaviv->DestroyPixmap(pixmap);\n\t\t\treturn NullPixmap;\n\t\t}\n'
    '\t\tvpix->state |= ST_DMABUF;\n\t}'
)
open(p, "w").write(s)

# 6. etnaviv/etnaviv_dri3.c: open /dev/dri/renderD128 directly for render nodes
p = "etnaviv/etnaviv_dri3.c"
s = open(p).read()
s = s.replace(
    '\tsnprintf(buf, sizeof(buf), "%s/card%d", DRM_DIR_NAME,\n\t\t (unsigned int)st.st_rdev & 0x7f);',
    '\tif (st.st_rdev & 0x80)\n\t\tsnprintf(buf, sizeof(buf), "%s/renderD%d", DRM_DIR_NAME, (unsigned int)(st.st_rdev & 0xff));\n'
    '\telse\n\t\tsnprintf(buf, sizeof(buf), "%s/card%d", DRM_DIR_NAME, (unsigned int)(st.st_rdev & 0x7f));'
)
open(p, "w").write(s)

# 7. configure.ac: fix bashism for BusyBox /bin/sh
p = "configure.ac"
s = open(p).read()
s = s.replace('ETNAVIV_LIBS+=" -letnaviv"', 'ETNAVIV_LIBS="$ETNAVIV_LIBS -letnaviv"')
open(p, "w").write(s)
PY

echo "[5/5] Building and installing armada_drv.so + etnadrm_gpu.so..."
mkdir -p m4
autoreconf -fi
# Note: omit --enable-etnadrm (configure.ac enables etnadrm only when left at default 'auto')
./configure --prefix=/usr --disable-vivante --disable-etnaviv --enable-dri3 \
    --with-etnaviv-source="$WORKDIR/etna_viv"
make -j2
make install

if [ -f "$SCRIPT_DIR/10-exword-armada.conf" ]; then
    cp -n /etc/X11/xorg.conf.d/10-exword.conf /etc/X11/xorg.conf.d/10-exword.conf.glamor.bak 2>/dev/null || true
    cp "$SCRIPT_DIR/10-exword-armada.conf" /etc/X11/xorg.conf.d/10-exword.conf
fi
if [ -f /root/.config/mpv/mpv.conf ]; then
    sed -i 's/^vo=gpu$/vo=xv/' /root/.config/mpv/mpv.conf
fi

rm -rf "$WORKDIR"
echo "Done! Dual-GPU Xorg (GC320 2D/Xv + GC600 3D DRI3) installed. Run: startx -- vt1"
