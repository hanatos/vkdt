#ifndef FDDM_H
#define FDDM_H

// tile size of the separation (fddm_sep.glsl)
#define FDDM_TX 16
#define FDDM_TY 32

// radii: colour low-pass (3 sigma at the default chroma on x-trans; main.c cuts there), the border
// around the tile for the leak smoothing (its radius: sigma 3 x-trans, 1.5 bayer), slope window
// (gaussian sigma 2), guide blur (3 sigma of 1)
#define FDDM_RZ 5
#define FDDM_FB 16 // colour repair blocks, one workgroup each
#define FDDM_RE_XTRANS 4
#define FDDM_RE_BAYER 2
#define FDDM_RW 3
#define FDDM_RG 3

// the denoising's colour pyramid: at most this many scales, none smaller than this
#define FDDM_DN_NP 10
#define FDDM_DN_MIN 32

// tile size of the denoising, and its window radius at full and half resolution
#define FDDM_RTX 32
#define FDDM_RTY 16
#define FDDM_DNR 4
#define FDDM_DNRH 2

#define FDDM_XTRANS_NHF 6
#define FDDM_XTRANS_NK  6
#define FDDM_BAYER_NHF  2
#define FDDM_BAYER_NK   3

// shared memory of the separation in 32-bit words, for a border of re
#define FDDM_Z(t, re) ((t) + 2*(re))
#define FDDM_M(t, re) (FDDM_Z(t, re) + 2*FDDM_RZ)
#define FDDM_G(t) ((t) + 2*FDDM_RW + 1)
#define FDDM_MAX(a, b) ((a) > (b) ? (a) : (b))
// no row padding: with it x-trans needs over 32 KB and its separation takes 50% longer
#define FDDM_MS(tx, re) FDDM_M(tx, re)
#define FDDM_SM_WORDS(tx, ty, re) (FDDM_M(ty, re)*FDDM_MS(tx, re))
#define FDDM_GH_WORDS(tx, ty) (2*(FDDM_G(ty) + 2*FDDM_RG)*FDDM_G(tx))
// slope data for the blocks past the tile, in sE after the guide
#define FDDM_XR_WORDS(tx, ty) (12*FDDM_G(ty) + 12*(tx) + 3*((ty)/2 + 1 + (tx)/2))
#define FDDM_SR_WORDS(tx, ty) (12*((ty) + 2*FDDM_RW - 1)*((tx)/2))
#define FDDM_SB_WORDS(tx, ty, nhf, nk, re) FDDM_MAX( \
    FDDM_MAX(FDDM_GH_WORDS(tx, ty), FDDM_SR_WORDS(tx, ty)), \
    FDDM_MAX((((nhf)+1)/2)*FDDM_M(ty, re)*FDDM_Z(tx, re), (((nk)+1)/2)*FDDM_Z(ty, re)*(tx)))
#define FDDM_SE_WORDS(tx, ty, nk, re) FDDM_MAX(FDDM_G(ty)*FDDM_G(tx) + FDDM_XR_WORDS(tx, ty), \
    FDDM_MAX((((nk)+1)/2)*FDDM_Z(tx, re)*FDDM_Z(ty, re), 3*(tx)*(ty)))
#define FDDM_SEP_BYTES(nhf, nk, re) (4*( \
    FDDM_SM_WORDS(FDDM_TX, FDDM_TY, re) + \
    FDDM_SB_WORDS(FDDM_TX, FDDM_TY, nhf, nk, re) + \
    FDDM_SE_WORDS(FDDM_TX, FDDM_TY, nk, re)))
#define FDDM_CL_WORDS(tx, ty) (3*((tx)/2)*((ty)/2) + (FDDM_G(ty) - 1)*(tx))

// layout of the per-frame tables, FDDM_TAB_N texels per pattern phase (6x6)
#define FDDM_TAB_IM 0   // flat-field leak, imaginary
#define FDDM_TAB_RE 5   // and real
#define FDDM_TAB_DC 10  // ripple of the low-passed mosaic
#define FDDM_TAB_CL 11  // slope window sum per colour (gba)
#define FDDM_TAB_GN 12  // 1/guide gaussian sum per colour (rgb)
#define FDDM_TAB_NL0 13 // noise of L at scale 0, per unit photosite variance of each colour
#define FDDM_TAB_NL1 14 // same at scale 1, equal for all phases
#define FDDM_TAB_NLP 15 // same for L, S - 1 and D on the colour pyramid, scales 1..FDDM_DN_NP
#define FDDM_TAB_NS (FDDM_TAB_NLP + FDDM_DN_NP)
#define FDDM_TAB_NT (FDDM_TAB_NS + FDDM_DN_NP)
// noise of the low-passed L and its covariance with S - 1 and D
#define FDDM_TAB_NLLP (FDDM_TAB_NT + FDDM_DN_NP)
#define FDDM_TAB_NCSL (FDDM_TAB_NLLP + FDDM_DN_NP)
#define FDDM_TAB_NCTL (FDDM_TAB_NCSL + FDDM_DN_NP)
#define FDDM_TAB_N  (FDDM_TAB_NCTL + FDDM_DN_NP)

#endif
