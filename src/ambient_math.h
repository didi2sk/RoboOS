/*
 * v0.195 Ambilight maths (plain C, integers only, no kernel headers - tools/test_ambient.c runs it on the PC).
 *
 * Input: a small LINEAR 10-bit RGB frame (u16 r,g,b per pixel) from the camera that looks at the TV.
 * Calibration: 8 points clicked on the picture, in 0.01 % of the frame width / height, clockwise from the
 * top left corner: TL, top middle, TR, right middle, BR, bottom middle, BL, left middle. The TV picture
 * is a Coons patch spanned by the four edges; every edge is a quadratic curve through its 3 points (the
 * middle point takes care of lens distortion) and its parameter is warped so that the middle point
 * is at u = 0.5 (that is exactly the perspective of a straight edge seen from the side).
 * Everything that needs the points is done ONCE in am_build() (sample pixels + LED map).
 */
#ifndef AMBIENT_MATH_H
#define AMBIENT_MATH_H

#define AM_MAXZ    128           /* zones around the picture */
#define AM_MAXLED  1024          /* LEDs in the strip */
#define AM_SAMP    9             /* samples per zone (3 along the edge x 3 into the picture) */
#define AM_DNRGB_MAX 489         /* LEDs in one DNRGB packet (489 * 3 + 4 = 1471 bytes) */

struct am_cfg {
    int pt[8][2];                 /* x, y in 0.01 % of the frame: TL, T, TR, R, BR, B, BL, L */
    int zt, zl, zr, zb;           /* zones: top, left, right, bottom (0 = none) */
    int depth;                    /* edge depth, % of the picture size (1-40) */
    int nt, nl, nr, nb;           /* LEDs on each side of the TV */
    int start;                    /* corner the strip starts at: 0 TL, 1 TR, 2 BR, 3 BL */
    int ccw;                      /* 1 = the strip runs counter-clockwise */
    int offset;                   /* shift in LEDs along the strip (may be negative) */
    int sat, bri, cr, cg, cb;     /* percent: saturation, brightness, R / G / B correction */
    int smooth;                   /* 0-100: time smoothing */
    int black;                    /* 0-60: below this 8-bit level the zone is dark (LEDs off) */
    int lb_top, lb_bot;           /* letterbox: TV height cut at the top / bottom, per mille (0-400) */
};

/* pixel of the small linear frame (w x h given to am_build): rgb[0..2] 10-bit linear light */
typedef void (*am_px_fn)(void *ctx, int x, int y, int *rgb);

struct am_map {
    int w, h, nz, nleds;
    int zbase[4], zn[4];          /* zone id of the first zone of top / left / right / bottom, count */
    unsigned short sx[AM_MAXZ * AM_SAMP], sy[AM_MAXZ * AM_SAMP];
    unsigned char la[AM_MAXLED], lb[AM_MAXLED], lw[AM_MAXLED], ls[AM_MAXLED];   /* LED: zone a, zone b, weight of b (0-255); la 255 = dark; ls = side 0 top 1 right 2 bottom 3 left */
};

struct am_state {
    int s[AM_MAXZ][3];            /* smoothed linear colour x16 (0-16383) */
    unsigned char on[AM_MAXZ];    /* zone lit (black threshold with hysteresis) */
    int first;
};

struct am_lb {                    /* letterbox follower: changes only after the new value stayed for `delay` ms */
    int cur, cand;
    unsigned int since;
};

void am_defaults(struct am_cfg *c);
/* 0 = ok, -1 bad numbers, -2 too many zones / LEDs */
int  am_build(struct am_map *m, const struct am_cfg *c, int w, int h);
void am_sample(const struct am_map *m, am_px_fn px, void *ctx, int zc[AM_MAXZ][3]);
/* smoothing + colour corrections + black threshold + gamma: zone colours 8-bit */
void am_step(struct am_state *st, const struct am_cfg *c, const struct am_map *m,
             int zc[AM_MAXZ][3], unsigned char zrgb[AM_MAXZ][3]);
void am_leds(const struct am_map *m, unsigned char zrgb[AM_MAXZ][3], unsigned char *led);
/* letterbox: black bars at the top and bottom of the TV picture in per mille of its height (0 = none) */
int  am_detect_bars(const struct am_cfg *c, am_px_fn px, void *ctx, int w, int h, int thr);
int  am_lb_update(struct am_lb *l, int found, unsigned int now_ms, unsigned int delay_ms);
/* one DNRGB packet starting at LED *next; returns its length, 0 when everything was sent */
int  am_dnrgb(unsigned char *out, int max, int timeout_s, const unsigned char *led, int nleds, int *next);
int  am_gamma(int lin16);         /* 0-16383 linear -> 0-255 */

#endif
