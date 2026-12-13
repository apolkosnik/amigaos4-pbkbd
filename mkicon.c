/*
 * mkicon - draw MediaKeys' Workbench icon and write it as <name>.info
 * (AmigaOS 4.1, icon.library V51+).  Run on the Amiga:
 *
 *   mkicon SYS:Utilities/Commodities/MediaKeys
 *
 * The picture (64 x 64, true colour: a loudspeaker with sound waves and
 * a key cap in front, like the icons of the system's commodities) is
 * computed here, so there is no image file.  Built with -DHOST on
 * another machine, it writes the picture as a PPM file to look at.  The icon is a tool icon with the tooltypes
 * DONOTWAIT and CX_PRIORITY=0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef HOST
#include <stdint.h>
typedef uint32_t uint32;
#else
#include <exec/exec.h>
#include <workbench/workbench.h>
#include <workbench/icon.h>
#include <proto/exec.h>
#include <proto/icon.h>
#include <proto/dos.h>
#endif
#include <stdio.h>

#define W 64
#define H 64

static uint32 pix[W * H];

/*
 * The picture is made of layers, each a shape with a colour that runs
 * from top to bottom, put one over the other and sampled 4 x 4 times
 * per pixel for smooth edges: a metal loudspeaker with three blue sound
 * waves, and in front of it at the bottom a dark key cap with a letter,
 * as the commodities' icons of AmigaOS 4.1 have one.
 */
static float px, py;            /* the sample point */
static float acc[4];            /* colour so far there: a, r, g, b; not premultiplied */

/* inside a rectangle with rounded corners of radius r? */
static int rrect(float x0, float y0, float x1, float y1, float r)
{
    float dx = 0, dy = 0;
    if (px < x0 || px > x1 || py < y0 || py > y1)
        return 0;
    if (px < x0 + r) dx = x0 + r - px; else if (px > x1 - r) dx = px - (x1 - r);
    if (py < y0 + r) dy = y0 + r - py; else if (py > y1 - r) dy = py - (y1 - r);
    return dx * dx + dy * dy <= r * r;
}

/* within d of the line from (x0,y0) to (x1,y1)? */
static int stroke(float x0, float y0, float x1, float y1, float d)
{
    float vx = x1 - x0, vy = y1 - y0, wx = px - x0, wy = py - y0;
    float t = (wx * vx + wy * vy) / (vx * vx + vy * vy);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    wx -= t * vx;
    wy -= t * vy;
    return wx * wx + wy * wy <= d * d;
}

/* inside the key cap's body?  12 wide each side of x = 32 at the base,
   10.4 at the top, with round corners */
static int key_body(void)
{
    float dx = px < 32 ? 32 - px : px - 32, hw, t = (py - 36) / 14, ex, ey;
    if (py < 35 || py > 59.4f)
        return 0;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    hw = 10.4f + 1.6f * t;
    if (dx > hw)
        return 0;
    if (py < 39 && dx > hw - 4) {
        ex = dx - (hw - 4); ey = 39 - py;
        return ex * ex + ey * ey <= 16;
    }
    if (py > 56.9f && dx > hw - 2.5f) {
        ex = dx - (hw - 2.5f); ey = py - 56.9f;
        return ex * ex + ey * ey <= 6.25f;
    }
    return 1;
}

/* put a colour over the sample: rgb c0 at height y0 running to c1 at y1 */
static void over(uint32 c0, uint32 c1, float y0, float y1, float alpha)
{
    float t = (py - y0) / (y1 - y0), c[3], a;
    int i;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    for (i = 0; i < 3; i++) {
        int s = 16 - 8 * i;
        c[i] = ((c0 >> s) & 255) * (1 - t) + ((c1 >> s) & 255) * t;
    }
    a = alpha + acc[0] * (1 - alpha);
    if (a <= 0)
        return;
    for (i = 0; i < 3; i++)
        acc[1 + i] = (c[i] * alpha + acc[1 + i] * acc[0] * (1 - alpha)) / a;
    acc[0] = a;
}

static void sample(void)
{
    acc[0] = acc[1] = acc[2] = acc[3] = 0;

    /* loudspeaker: a magnet box and a cone that opens to the right,
       then three sound waves.  Its lower edge is 5 pixels above the key
       cap's, as the subjects of the system's icons are */
    {
        float dy = py < 35.5f ? 35.5f - py : py - 35.5f, hh, r, dx = px - 22, ey = py - 35.5f;
        if (rrect(4, 26, 17, 45, 3))
            over(0xaab0b8, 0x40454c, 26, 45, 1);
        if (px >= 15 && px <= 31) {
            hh = 8 + (px - 15) / 16 * 11.5f;                /* 8 at the box, 19.5 at the rim */
            if (dy <= hh) {
                over(0xc2c8d0, 0x383d44, 16, 55, 1);
                if (px > 29)
                    over(0x30343a, 0x30343a, 0, 1, 0.55f);  /* the rim's edge */
                else if (dy <= hh - 2.5f && py < 35.5f)
                    over(0xffffff, 0xffffff, 0, 1, 0.30f * (1 - dy / hh));  /* gloss */
            }
        }
        r = dx * dx + ey * ey;
        if (dx > 0 && (ey < 0 ? -ey : ey) <= dx * 0.95f) {
            float d;
            int i;
            for (i = 0; i < 3; i++) {
                float rad = 17.5f + 8.5f * i;
                d = r - rad * rad;
                if (d < 0) d = -d;
                if (d <= 2 * rad * 1.7f)                    /* within 1.7 of the circle */
                    over(0x7cc0ff, 0x1c58b8, 16, 55, 1);
            }
        }
    }

    /* key cap, 24 x 25 at the bottom centre: a dark body that widens
       a little from its rounded top to the base; a dished top face
       that is lightest at its lower middle and fades into the body at
       its edges; under it a front slope over the full width, darker
       towards the sides and the bottom; a black line under the base; a
       small letter in the face's upper left */
    if (key_body()) {
        float u = (px - 32) / 12, g, e;
        over(0x464648, 0x262628, 36, 52, 1);                    /* side walls */
        if (py >= 51.5f) {                                      /* front slope */
            g = (0x44 - (py - 52) * 5.6f) * (1 - 0.45f * u * u);
            if (g < 2)
                g = 2;
            over(0x010101 * (uint32)g, 0x010101 * (uint32)g, 0, 1, 1);
        }
        if (rrect(23.4f, 36, 40.6f, 52.4f, 4.5f)) {             /* top face */
            float t = (py - 36) / 12, v = (px - 32) / 8.6f;
            g = t <= 1 ? 0x24 + t * (0x79 - 0x24) : 0x79 - (t - 1) * 0x30;
            g *= 1 - 0.36f * v * v;
            e = px - 23.4f;                                     /* distance to the edge */
            if (40.6f - px < e) e = 40.6f - px;
            if (py - 36 < e) e = py - 36;
            if (52.4f - py < e) e = 52.4f - py;
            e /= 1.4f;
            over(0x010101 * (uint32)g, 0x010101 * (uint32)g, 0, 1, e > 1 ? 1 : e);
        }
    }
    if (rrect(21, 59, 43, 60, 0.5f))
        over(0x030303, 0x030303, 0, 1, 0.9f);
    if (stroke(29.5f, 38.3f, 30.8f, 43.7f, 0.8f))
        over(0xcccccc, 0xcccccc, 0, 1, 1);
    else if (stroke(28.9f, 38.6f, 26.0f, 43.7f, 0.55f) ||
             stroke(26.8f, 42.5f, 30.2f, 42.5f, 0.5f))
        over(0x9c9c9c, 0x9c9c9c, 0, 1, 1);
}

static void paint(void)
{
    int x, y, i, j, k;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            float sum[4] = { 0, 0, 0, 0 };
            uint32 c;
            for (j = 0; j < 4; j++)
                for (i = 0; i < 4; i++) {
                    px = x + (i + 0.5f) / 4;
                    py = y + (j + 0.5f) / 4;
                    sample();
                    sum[0] += acc[0];
                    for (k = 1; k < 4; k++)
                        sum[k] += acc[k] * acc[0];
                }
            c = (uint32)(sum[0] / 16 * 255 + 0.5f) << 24;
            if (sum[0] > 0)
                for (k = 1; k < 4; k++)
                    c |= (uint32)(sum[k] / sum[0] + 0.5f) << (24 - 8 * k);
            pix[y * W + x] = c;
        }
}

#ifdef HOST
int main(int argc, char **argv)
{
    FILE *f = fopen(argc > 1 ? argv[1] : "icon.ppm", "wb");
    int i;
    paint();
    fprintf(f, "P6 %d %d 255\n", W, H);
    for (i = 0; i < W * H; i++) {
        uint32 c = pix[i], a = c >> 24, k;
        for (k = 0; k < 3; k++) {
            uint32 v = (c >> (16 - 8 * k)) & 255, bg = 0xa8;    /* over Workbench grey */
            fputc((v * a + bg * (255 - a)) / 255, f);
        }
    }
    fclose(f);
    return 0;
}
#else
int main(int argc, char **argv)
{
    static STRPTR tooltypes[] = { "DONOTWAIT", "CX_PRIORITY=0", NULL };
    struct Library *IconBase;
    struct IconIFace *IIcon = NULL;
    struct DiskObject *dobj = NULL;
    int rc = 10;

    if (argc != 2) {
        printf("usage: mkicon <file name without .info>\n");
        return 20;
    }
    IconBase = IExec->OpenLibrary("icon.library", 51);
    if (IconBase)
        IIcon = (struct IconIFace *)IExec->GetInterface(IconBase, "main", 1, NULL);
    if (!IIcon) {
        printf("mkicon: icon.library V51 is needed\n");
        goto out;
    }
    paint();
    /* start from the system's default tool icon; its own planar
       picture is dropped when the icon is written (below) */
    if (!(dobj = IIcon->GetIconTags(NULL, ICONGETA_GetDefaultType, WBTOOL, TAG_DONE))) {
        printf("mkicon: no default tool icon\n");
        goto out;
    }
    IIcon->IconControl(dobj, ICONCTRLA_SetImageDataFormat, IDFMT_DIRECTMAPPED, TAG_DONE);
    IIcon->IconControl(dobj, ICONCTRLA_SetWidth, W, ICONCTRLA_SetHeight, H, TAG_DONE);
    IIcon->IconControl(dobj, ICONCTRLA_SetImageData1, pix,
                       ICONCTRLA_SetImageData2, NULL, TAG_DONE);
    IIcon->IconControl(dobj, ICONCTRLA_SetFrameless, TRUE, TAG_DONE);
    dobj->do_ToolTypes = tooltypes;
    dobj->do_CurrentX = NO_ICON_POSITION;
    dobj->do_CurrentY = NO_ICON_POSITION;
    if (!IIcon->PutIconTags(argv[1], dobj, ICONPUTA_NotifyWorkbench, TRUE,
                          ICONPUTA_DropPlanarIconImage, TRUE, TAG_DONE)) {
        printf("mkicon: can't write %s.info (error %ld)\n", argv[1], (long)IDOS->IoErr());
        goto out;
    }
    printf("%s.info written\n", argv[1]);
    rc = 0;
out:
    if (dobj) {
        dobj->do_ToolTypes = NULL;
        IIcon->FreeDiskObject(dobj);
    }
    if (IIcon)
        IExec->DropInterface((struct Interface *)IIcon);
    if (IconBase)
        IExec->CloseLibrary(IconBase);
    return rc;
}
#endif
