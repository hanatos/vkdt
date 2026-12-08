# fddm: frequency-domain demosaicing

demosaics bayer and x-trans raw images by separating luminance and colour in the
frequency domain. it can also denoise colour and luminance. denoising and the
fix for dark pixels next to bright lights need the noise of the raw data, from a
[noise profile](../../../../doc/howto/noise-profiling/readme.md) or from the
noise parameters of [i-raw](../i-raw/readme.md).

the preset `fddm.pst` replaces [demosaic](../demosaic/readme.md) with this
module and inserts [hotpx](../hotpx/readme.md) before it: a hot photosite left
in the raw becomes a bright coloured spot about three pixels wide, surrounded by
a darker ring. [denoise](../denoise/readme.md) is required for the black and
white points and for cropping the black borders. set its `strength` to 0 when
denoising in this module. the preset does that and relies on a noise profile for
the camera. without one, nothing gets denoised.

when the output is a third of the input width or less (bayer), or 1/4.5 or less
(x-trans), as for thumbnails, the module uses the half size kernel of demosaic,
without denoising.

## connectors

* `input` mosaic input with single channel per pixel. denoising and the fix for
  dark pixels next to bright lights need a noise profile for the camera or the
  noise parameters of i-raw
* `output` demosaiced output with colour per pixel

## parameters

* `chroma` bandwidth of the colour low-pass, as a fraction of the distance to
  the nearest carrier frequency. higher values give sharper colour but more
  false colour
* `cline` colour-line correction, removes colour-edge detail from the luminance
* `lumadn` luminance denoising, as a blend from the undenoised (0) to the fully
  denoised (1) luminance. also corrects the brightness of clipped shadows. 0 by
  default
* `coldn` colour denoising, as the same blend for the colour. also corrects the
  colour of clipped shadows. 1 by default

the shadow correction follows these blends, since noise left in the image gets
clipped at black again on display.

## technical

the spectrum of a raw mosaic is the luminance around zero frequency, plus the
colour differences modulated onto a few carrier frequencies that depend on the
pattern (alleysson et al. 2005, dubois 2005, and rafinazari and dubois 2014 for
x-trans). the module demodulates the mosaic at each carrier and filters the
result with a gaussian low-pass to get the colour differences. these give the
offset of each channel from the luminance, and the luminance at a photosite is
its value minus the offset of its channel.

each colour difference appears at several carriers, and fine luminance detail
leaks into some of these copies, which are weighted down by their leak. on
x-trans the copies are complex and the true colour difference is real, so the
leak of a copy is its imaginary part. on bayer the copies are real, and only the
colour difference at the horizontal and the vertical nyquist frequency has two
copies to weight: the leak of each is its own energy plus the squared image
gradient in its direction. on a flat field, the low-pass also passes a small
part of the mosaic pattern. this error is subtracted. colour is stored as a
ratio to the luminance, which keeps its strength from bleeding into dark areas
next to bright ones.

since the colour is low-passed, the detail at colour edges ends up in the
luminance. the colour-line correction estimates this detail from the local slope
of each colour against the mosaic blurred per colour, and removes it from the
luminance.

the low-passed colour is a mean weighted by luminance, so next to a much
brighter area such as a light it takes on that area's colour. the luminance of
dark pixels there comes out wrong or negative, which shows as dark or coloured
dots along the edge. where the low-pass window is brighter than a pixel by more
than four noise deviations, the colour is estimated again from the pixel's own
side of the edge. each colour is fitted as a ratio to a luminance envelope, the
3x3 median of the white balanced mosaic, by weighted least squares. both
estimates are blended by their expected errors.

denoising uses wiener shrinkage on edge-avoiding a-trous wavelets, after condat
(2010) and dammertz et al. (2010). the noise of the raw data is carried through
the weights of the separation to the noise of the luminance and the colour at
every wavelet scale. each scale is shrunk twice: a first pass gives a pilot
estimate, and the gains of the second pass are computed from it. the colour is
denoised on a pyramid of up to ten scales, and less so where the luminance shows
detail well above the noise, so that fine detail keeps its colour. the luminance
is denoised on its two finest scales at full resolution and on the coarser
scales of the pyramid. in deep shadows the raw data is clipped at black, which
raises its mean and shifts the colour of the noise, typically towards purple.
the unclipped mean of each channel is recovered following foi (2009), and both
the colour and the luminance denoising use it. this is only as accurate as the
read noise in the noise profile.
