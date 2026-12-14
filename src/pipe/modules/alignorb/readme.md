# alignorb: align a still image to a reference image with orb features

this module warps an image so that it matches a reference image. it is
meant for burst photographs and exposure brackets taken by hand, for instance
in front of `hdrmerge`. it needs no manual input. the module detects features
in both images, matches them, estimates an affine matrix or a homography, and
resamples the image.

the features are ORB features: oriented FAST corners and rotated BRIEF
descriptors. the method is the one of OpenCV and of the paper "ORB: an
efficient alternative to SIFT or SURF" by rublee, rabaud, konolige and bradski.
the descriptor needs 32 bytes and the matching uses the hamming distance. both
are fast on the gpu. the sampling pattern of the descriptor is a copy of the
table of OpenCV. the licence of OpenCV is in `LICENCE.opencv`.

the features do not depend on the exposure of the image. the module converts
the luminance to a logarithmic scale before it detects features, so a change
of exposure only adds a constant. this means you can align the frames of an
exposure bracket.

the images for the feature detection are separate from the image that the
module warps. connect the same image to `input` and `alignsrc` to align it
directly. you can also detect features in a version of the image that is easy
to match, and warp a different version, for instance a tonemapped image. the
three images can have different sizes. the matrix is relative to the image
size.

if the module finds no valid transformation, it copies the input image to the
output. if `alignsrc` or `aligndst` is not connected, it copies the input image
as well.

## parameters

* `model` the transformation model: affine (6 degrees of freedom) or homography (8 dof).
* `maxfeat` the number of features to deep form detection per image.
* `maxdim` pyramid reduction so that the longer side is not larger than maxdim. a larger value is more accurate and slower
* `fast` the threshold of the FAST corner detector. a smaller value yields more corners in flat areas
* `ratio` a match is valid if the best distance is smaller than the second best distance times this ratio. a smaller value gives fewer and more reliable matches
* `rthresh` the maximum distance in pixels between the transformed reference feature and the feature in the other image for the match to count as an inlier

## connectors

* `input` the image pixels that the module warps. the output has the size of this image
* `output` the warped input image, aligned to the reference image. the area where the warped image has no data is black
* `alignsrc` the image of which the module detects features. the module aligns this image. it is usually a version of `input`, for instance with a different tone curve, or the same image
* `aligndst` the reference image of which the module detects features. it stays static

## technical

for each of the two images the module creates the following compute nodes.

* `pyramid` builds an image pyramid with 8 levels, each smaller by the factor 1.2. each pixel is the average of a box of the input. the values are the logarithm of the luminance, rounded to integers from 0 to 255. this is the same range as an image with 8 bit, for which the thresholds of the algorithm are made
* `nms` runs the FAST test with 9 pixels on a circle of radius 3 and computes a score. it keeps a corner if its score is larger than the score of the 8 neighbours. the harris response of the 7x7 block ranks the corners, as in OpenCV
* `select` keeps the strongest corners of each level. a quota for each level decreases with the factor 1.2. the rank does not depend on the order of the threads
* `describe` computes the orientation from the centre of mass of a disc with a radius of 15 pixels. then it rotates the 256 point pairs of the BRIEF pattern by this angle, blurs the pixels with a gaussian filter of 7x7, and compares the values. one work group processes one keypoint and each thread computes one bit

the remaining nodes work on both images.

* `match` finds the nearest and second nearest descriptor with the hamming distance. it keeps a match if it passes the ratio test and is the best match in both directions
* `solve` runs in one work group. each thread tests random minimal samples (RANSAC). the best hypothesis is refitted to its inliers with linear least squares, then with Gauss-Newton iterations that minimise the reprojection error. the matrix is converted to the pixel coordinates of the images. a result needs at least 8 inliers
* `align` samples the input image with bilinear filtering at the position the matrix gives for each output pixel

the matrix maps the pixel corner coordinates of the `aligndst` image to the pixel
corner coordinates of the `alignsrc` image.

## limitations

the module estimates one global transformation. it does not model parallax or
lens distortion. an object that moves in the scene breaks the model only if
most of the matches are on that object.

orb features are not invariant to a change of scale, but the pyramid covers a
change of scale up to about 3.6 times. the module needs images of at least 70
pixels on each side after the reduction.

the module supports a feature buffer of at most 1024 features. the detector
keeps at most 32768 candidates before it selects the strongest features.

## tests

the script `check_alignment.py` runs the module on pairs of images with a known
homography. it uses the generator `generate_test_images.py` of the module
`algnsurf`. the script prints the error of the aligned image. it also prints the
error of the image that the true matrix gives. the module passes if both errors
are about equal. run the check from the root of the repository, where
`bin/vkdt-cli` exists:

    python3 src/pipe/modules/alignorb/check_alignment.py
