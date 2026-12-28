/* Hindsight's config.h for FLAME's libmp3lame: what LAME's ./configure --disable-decoder finds
   on macOS, less what the library's sources never read. The two architectures differ only in
   their vector routines (picked at run time on Intel) and USE_FAST_LOG. */
#ifndef LAME_CONFIG_H
#define LAME_CONFIG_H

#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_FENV_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIMITS_H 1
#define HAVE_STDINT_H 1
#define HAVE_STRING_H 1
#define HAVE_SYSCTLBYNAME 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define STDC_HEADERS 1
#define LAME_LIBRARY_BUILD 1
#define TAKEHIRO_IEEE754_HACK 0
#define PACKAGE "lame"
#define VERSION "4.1beta1"

typedef float ieee754_float32_t;
typedef double ieee754_float64_t;

#if defined(__x86_64__)
# define HAVE_SSE2_INTRINSICS 1
# define HAVE_AVX2_INTRINSICS 1
# define HAVE_AVX512_INTRINSICS 1
# define USE_FAST_LOG 1
#elif defined(__aarch64__)
# define HAVE_NEON_INTRINSICS 1
#endif

#endif
