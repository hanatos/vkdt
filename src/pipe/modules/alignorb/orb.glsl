// Common definitions for the ORB feature pipeline.
// ORB is oriented FAST keypoints with rotated BRIEF descriptors.
// The paper is: Rublee, Rabaud, Konolige and Bradski, ORB: an efficient alternative to SIFT or SURF, ICCV 2011.
// This code follows the implementation of OpenCV (orb.cpp).
// The licence of OpenCV is in the file LICENCE.opencv.
#ifndef ALIGNORB_ORB_GLSL
#define ALIGNORB_ORB_GLSL

#define ORB_LEVELS   8      // number of levels of the image pyramid
#define ORB_BORDER   31     // keypoints must be this far from the border of a level
#define CAND_MAX     32768  // maximum number of keypoint candidates before the selection
#define CAND_STRIDE  4      // one candidate: x, y, level, harris response
#define SEL_STRIDE   8      // one keypoint: x, y, size, response, angle, level, x on the level, y on the level
#define FEAT_STRIDE  16     // one feature: the keypoint, followed by 8 words with the 256 bits of the descriptor
#define DESC_WORDS   8

// Position of the values in a keypoint record.
// The values x, y, size, response and angle are floats. The other values are integers.
// The buffers store all of them as uint. Use uintBitsToFloat() to read a float.
#define KP_X      0   // position in pixels of the image, pixel corner coordinates
#define KP_Y      1
#define KP_SIZE   2   // diameter of the patch in pixels of the image
#define KP_RESP   3   // harris response
#define KP_ANGLE  4   // orientation in radians
#define KP_LEVEL  5   // level of the pyramid
#define KP_LX     6   // position in pixels of the level
#define KP_LY     7

// Module parameters. The layout must match shader_params_t in main.c.
layout(std140, set = 0, binding = 1) uniform params_t
{
  int   fast;        // threshold of the FAST detector
  float ratio;       // maximum distance ratio of best and second best match
  float rthresh;     // maximum reprojection error of an inlier in pixels
  int   maxfeat;     // maximum number of features per image
  int   model;       // transformation model: 0 affine, 1 homography
  int   pad0, pad1, pad2;
  ivec4 dim[2];      // size of the two images: input and align
  ivec4 lvl[2*ORB_LEVELS]; // for each image and level: width, height, offset in the pyramid buffer
  ivec4 quota[2];    // number of features for each level, in 8 integers
} params;

ivec4 level_info(int img, int level)
{
  return params.lvl[img * ORB_LEVELS + level];
}

int level_quota(int level)
{
  return params.quota[level >> 2][level & 3];
}

#endif
