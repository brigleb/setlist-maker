/*
 * Modified on 2026-12-16 for FLAME
 * (https://github.com/marcoarment/flame): ARM NEON 4-step block-recurrence
 * acceleration of filterYule/filterButter ReplayGain filters. See
 * CHANGES.patch.
 */
/*
 *  ReplayGainAnalysis - analyzes input samples and give the recommended dB change
 *  Copyright (C) 2001 David Robinson and Glen Sawyer
 *  Improvements and optimizations added by Frank Klemm, and by Marcel Muller 
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 *  concept and filter values by David Robinson (David@Robinson.org)
 *    -- blame him if you think the idea is flawed
 *  original coding by Glen Sawyer (mp3gain@hotmail.com)
 *    -- blame him if you think this runs too slowly, or the coding is otherwise flawed
 *
 *  lots of code improvements by Frank Klemm ( http://www.uni-jena.de/~pfk/mpp/ )
 *    -- credit him for all the _good_ programming ;)
 *
 *
 *  For an explanation of the concepts and the basic algorithms involved, see
 *  David Robinson's ReplayGain proposal (2001), kept as the ReplayGain
 *  specification on the Hydrogenaudio wiki.
 */

/*
 *  Here's the deal. Call
 *
 *    InitGainAnalysis ( long samplefreq );
 *
 *  to initialize everything. Call
 *
 *    AnalyzeSamples ( const Float_t*  left_samples,
 *                     const Float_t*  right_samples,
 *                     size_t          num_samples,
 *                     int             num_channels );
 *
 *  as many times as you want, with as many or as few samples as you want.
 *  If mono, pass the sample buffer in through left_samples, leave
 *  right_samples NULL, and make sure num_channels = 1.
 *
 *    GetTitleGain()
 *
 *  will return the recommended dB level change for all samples analyzed
 *  SINCE THE LAST TIME you called GetTitleGain() OR InitGainAnalysis().
 *
 *  Pseudo-code to process several songs:
 *
 *    Float_t       l_samples [4096];
 *    Float_t       r_samples [4096];
 *    size_t        num_samples;
 *    unsigned int  num_songs;
 *    unsigned int  i;
 *
 *    InitGainAnalysis ( 44100 );
 *    for ( i = 1; i <= num_songs; i++ ) {
 *        while ( ( num_samples = getSongSamples ( song[i], left_samples, right_samples ) ) > 0 )
 *            AnalyzeSamples ( left_samples, right_samples, num_samples, 2 );
 *        fprintf ("Recommended dB change for song %2d: %+6.2f dB\n", i, GetTitleGain() );
 *    }
 */

/*
 *  So here's the main source of potential code confusion:
 *
 *  The filters applied to the incoming samples are IIR filters,
 *  meaning they rely on up to <filter order> number of previous samples
 *  AND up to <filter order> number of previous filtered samples.
 *
 *  I set up the AnalyzeSamples routine to minimize memory usage and interface
 *  complexity. The speed isn't compromised too much (I don't think), but the
 *  internal complexity is higher than it should be for such a relatively
 *  simple routine.
 *
 *  Optimization/clarity suggestions are welcome.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lame.h"
#include "machine.h"
#include "gain_analysis.h"
#if defined(__aarch64__) && !defined(TAKEHIRO_IEEE754_HACK_DOUBLE)
#include <arm_neon.h>
#define GA_NEON 1
#endif

/* for each filter: */
/* [0] 48 kHz, [1] 44.1 kHz, [2] 32 kHz, [3] 24 kHz, [4] 22050 Hz, [5] 16 kHz, [6] 12 kHz, [7] is 11025 Hz, [8] 8 kHz */

#ifdef _MSC_VER
#pragma warning ( disable : 4305 )
#endif


/*lint -save -e736 loss of precision */
static const Float_t ABYule[9][multiple_of(4, 2 * YULE_ORDER + 1)] = {
    /* 20                 18                 16                 14                 12                 10                 8                  6                  4                  2                 0                 19                 17                 15                 13                 11                 9                  7                  5                  3                  1              */
    { 0.00288463683916,  0.00012025322027,  0.00306428023191,  0.00594298065125, -0.02074045215285,  0.02161526843274, -0.01655260341619, -0.00009291677959, -0.00123395316851, -0.02160367184185, 0.03857599435200, 0.13919314567432, -0.86984376593551,  2.75465861874613, -5.87257861775999,  9.48293806319790,-12.28759895145294, 13.05504219327545,-11.34170355132042,  7.81501653005538, -3.84664617118067},
    {-0.00187763777362,  0.00674613682247, -0.00240879051584,  0.01624864962975, -0.02596338512915,  0.02245293253339, -0.00834990904936, -0.00851165645469, -0.00848709379851, -0.02911007808948, 0.05418656406430, 0.13149317958808, -0.75104302451432,  2.19611684890774, -4.39470996079559,  6.85401540936998, -8.81498681370155,  9.47693607801280, -8.54751527471874,  6.36317777566148, -3.47845948550071},
    {-0.00881362733839,  0.00651420667831, -0.01390589421898,  0.03174092540049,  0.00222312597743,  0.04781476674921, -0.05588393329856,  0.02163541888798, -0.06247880153653, -0.09331049056315, 0.15457299681924, 0.02347897407020, -0.05032077717131,  0.16378164858596, -0.45953458054983,  1.00595954808547, -1.67148153367602,  2.23697657451713, -2.64577170229825,  2.84868151156327, -2.37898834973084},
    {-0.02950134983287,  0.00205861885564, -0.00000828086748,  0.06276101321749, -0.00584456039913, -0.02364141202522, -0.00915702933434,  0.03282930172664, -0.08587323730772, -0.22613988682123, 0.30296907319327, 0.00302439095741,  0.02005851806501,  0.04500235387352, -0.22138138954925,  0.39120800788284, -0.22638893773906, -0.16276719120440, -0.25656257754070,  1.07977492259970, -1.61273165137247},
    {-0.01760176568150, -0.01635381384540,  0.00832043980773,  0.05724228140351, -0.00589500224440, -0.00469977914380, -0.07834489609479,  0.11921148675203, -0.11828570177555, -0.25572241425570, 0.33642304856132, 0.02977207319925, -0.04237348025746,  0.08333755284107, -0.04067510197014, -0.12453458140019,  0.47854794562326, -0.80774944671438,  0.12205022308084,  0.87350271418188, -1.49858979367799},
    { 0.00541907748707, -0.03193428438915, -0.01863887810927,  0.10478503600251,  0.04097565135648, -0.12398163381748,  0.04078262797139, -0.01419140100551, -0.22784394429749, -0.14351757464547, 0.44915256608450, 0.03222754072173,  0.05784820375801,  0.06747620744683,  0.00613424350682,  0.22199650564824, -0.42029820170918,  0.00213767857124, -0.37256372942400,  0.29661783706366, -0.62820619233671},
    {-0.00588215443421, -0.03788984554840,  0.08647503780351,  0.00647310677246, -0.27562961986224,  0.30931782841830, -0.18901604199609,  0.16744243493672,  0.16242137742230, -0.75464456939302, 0.56619470757641, 0.01807364323573,  0.01639907836189, -0.04784254229033,  0.06739368333110, -0.33032403314006,  0.45054734505008,  0.00819999645858, -0.26806001042947,  0.29156311971249, -1.04800335126349},
    {-0.00749618797172, -0.03721611395801,  0.06920467763959,  0.01628462406333, -0.25344790059353,  0.15558449135573,  0.02377945217615,  0.17520704835522, -0.14289799034253, -0.53174909058578, 0.58100494960553, 0.01818801111503,  0.02442357316099, -0.02505961724053, -0.05246019024463, -0.23313271880868,  0.38952639978999,  0.14728154134330, -0.20256413484477, -0.31863563325245, -0.51035327095184},
    {-0.02217936801134,  0.04788665548180, -0.04060034127000, -0.11202315195388, -0.02459864859345,  0.14590772289388, -0.10214864179676,  0.04267842219415, -0.00275953611929, -0.42163034350696, 0.53648789255105, 0.04704409688120,  0.05477720428674, -0.18823009262115, -0.17556493366449,  0.15113130533216,  0.26408300200955, -0.04678328784242, -0.03424681017675, -0.43193942311114, -0.25049871956020}
};

static const Float_t ABButter[9][multiple_of(4, 2 * BUTTER_ORDER + 1)] = {
    /* 5                4                  3                  2                 1              */
    {0.98621192462708, 0.97261396931306, -1.97242384925416, -1.97223372919527, 0.98621192462708},
    {0.98500175787242, 0.97022847566350, -1.97000351574484, -1.96977855582618, 0.98500175787242},
    {0.97938932735214, 0.95920349965459, -1.95877865470428, -1.95835380975398, 0.97938932735214},
    {0.97531843204928, 0.95124613669835, -1.95063686409857, -1.95002759149878, 0.97531843204928},
    {0.97316523498161, 0.94705070426118, -1.94633046996323, -1.94561023566527, 0.97316523498161},
    {0.96454515552826, 0.93034775234268, -1.92909031105652, -1.92783286977036, 0.96454515552826},
    {0.96009142950541, 0.92177618768381, -1.92018285901082, -1.91858953033784, 0.96009142950541},
    {0.95856916599601, 0.91885558323625, -1.91713833199203, -1.91542108074780, 0.95856916599601},
    {0.94597685600279, 0.89487434461664, -1.89195371200558, -1.88903307939452, 0.94597685600279}
};

/*lint -restore */

#ifdef _MSC_VER
#pragma warning ( default : 4305 )
#endif

/**
 * \internal
 * \brief Computes one output sample of the Yule filter.
 *
 * filterYule() and filterYule2() use it for every channel.
 *
 * \param input   the input sample. The 10 samples before it are read too.
 * \param output  where the output sample goes. The 10 outputs before it are
 *                read.
 * \param kernel  the filter coefficients.
 * \param result  the variable that gets the output sample.
 */
#define YULE_SAMPLE(input, output, kernel, result)                                  \
    do {                                                                            \
        Float_t y0 =  (input)[-10] * (kernel)[ 0];                                  \
        Float_t y2 =  (input)[ -9] * (kernel)[ 1];                                  \
        Float_t y4 =  (input)[ -8] * (kernel)[ 2];                                  \
        Float_t y6 =  (input)[ -7] * (kernel)[ 3];                                  \
        Float_t s00 = y0 + y2 + y4 + y6;                                            \
        Float_t y8 =  (input)[ -6] * (kernel)[ 4];                                  \
        Float_t yA =  (input)[ -5] * (kernel)[ 5];                                  \
        Float_t yC =  (input)[ -4] * (kernel)[ 6];                                  \
        Float_t yE =  (input)[ -3] * (kernel)[ 7];                                  \
        Float_t s01 = y8 + yA + yC + yE;                                            \
        Float_t yG =  (input)[ -2] * (kernel)[ 8] + (input)[ -1] * (kernel)[ 9];    \
        Float_t yK =  (input)[  0] * (kernel)[10];                                  \
                                                                                    \
        Float_t s1 = s00 + s01 + yG + yK;                                           \
                                                                                    \
        Float_t x1 = (output)[-10] * (kernel)[11] + (output)[ -9] * (kernel)[12];   \
        Float_t x5 = (output)[ -8] * (kernel)[13] + (output)[ -7] * (kernel)[14];   \
        Float_t x9 = (output)[ -6] * (kernel)[15] + (output)[ -5] * (kernel)[16];   \
        Float_t xD = (output)[ -4] * (kernel)[17] + (output)[ -3] * (kernel)[18];   \
        Float_t xH = (output)[ -2] * (kernel)[19] + (output)[ -1] * (kernel)[20];   \
                                                                                    \
        Float_t s2 = x1 + x5 + x9 + xD + xH;                                        \
                                                                                    \
        (result) = (Float_t)(s1 - s2);                                              \
    } while (0)

/**
 * \internal
 * \brief Computes one output sample of the Butterworth filter.
 *
 * filterButter() and filterButter2() use it for every channel.
 *
 * \param input   the input sample. The 2 samples before it are read too.
 * \param output  where the output sample goes. The 2 outputs before it are
 *                read.
 * \param kernel  the filter coefficients.
 * \param result  the variable that gets the output sample.
 */
#define BUTTER_SAMPLE(input, output, kernel, result)                                \
    do {                                                                            \
        Float_t s1 =  (input)[-2] * (kernel)[0] +  (input)[-1] * (kernel)[2]        \
                   +  (input)[ 0] * (kernel)[4];                                    \
        Float_t s2 = (output)[-2] * (kernel)[1] + (output)[-1] * (kernel)[3];       \
        (result) = (Float_t)(s1 - s2);                                              \
    } while (0)

/* When calling this procedure, make sure that ip[-order] and op[-order] point to real data! */

static void
filterYule(const Float_t * input, Float_t * output, size_t nSamples, const Float_t * const kernel)
{
#if defined(GA_NEON) && defined(__aarch64__)
    if (sizeof(Float_t) == 4 && nSamples >= 6) {
        float const k0 = kernel[0], k1 = kernel[1], k2 = kernel[2], k3 = kernel[3];
        float const k4 = kernel[4], k5 = kernel[5], k6 = kernel[6], k7 = kernel[7];
        float const k8 = kernel[8], k9 = kernel[9], k10 = kernel[10];
        /* 4-step exact block recurrence for 10th-order AR:
           y[n+r] = sum_{m=0..r} C[r][m]*f[n+m] - sum_{j=0..9} M[r][j]*y[n-1-j]
           Breaks the 10-tap serial dependency chain into 4-wide NEON vector ops. */
        float   a[10];
        float   C[4][4], M[4][10];
        int     r, j, m;
        for (j = 0; j < 10; j++)
            a[j] = kernel[20 - j];
        for (r = 0; r < 4; r++) {
            for (m = 0; m < 4; m++) C[r][m] = (m == r) ? 1.0f : 0.0f;
            for (j = 0; j < 10; j++) M[r][j] = 0.0f;
            for (j = 1; j <= 10; j++) {
                float const aj = a[j - 1];
                if (r - j >= 0) {
                    for (m = 0; m <= r - j; m++) C[r][m] -= aj * C[r - j][m];
                    for (m = 0; m < 10; m++) M[r][m] -= aj * M[r - j][m];
                }
                else
                    M[r][j - r - 1] += aj;
            }
        }
        {
            /* Columns of C and M as 4-lane NEON vectors */
            float const c0a[4] = { C[0][0], C[1][0], C[2][0], C[3][0] };
            float const c1a[4] = { 0.0f,    C[1][1], C[2][1], C[3][1] };
            float const c2a[4] = { 0.0f,    0.0f,    C[2][2], C[3][2] };
            float const c3a[4] = { 0.0f,    0.0f,    0.0f,    C[3][3] };
            float32x4_t const vc0 = vld1q_f32(c0a), vc1 = vld1q_f32(c1a);
            float32x4_t const vc2 = vld1q_f32(c2a), vc3 = vld1q_f32(c3a);
            float32x4_t vm[10];
            for (j = 0; j < 10; j++) {
                float const mj[4] = { M[0][j], M[1][j], M[2][j], M[3][j] };
                vm[j] = vld1q_f32(mj);
            }
            /* y2 = [y-12, y-11, y-10, y-9], y1 = [y-8..y-5], y0 = [y-4..y-1] */
            float const y2_init[4] = { 0.0f, 0.0f, output[-10], output[-9] };
            float32x4_t y2 = vld1q_f32(y2_init);
            float32x4_t y1 = vld1q_f32(output - 8);
            float32x4_t y0 = vld1q_f32(output - 4);
            float32x4_t x0 = vld1q_f32(input - 10);
            float32x4_t x1 = vld1q_f32(input - 6);
            float32x4_t x2 = vld1q_f32(input - 2);
            while (nSamples >= 6) {
                float32x4_t const x3 = vld1q_f32(input + 2);
                float32x4_t s1 = vmulq_n_f32(x0, k0);
                float32x4_t acc, p01, p23;
                s1 = vfmaq_n_f32(s1, vextq_f32(x0, x1, 1), k1);
                s1 = vfmaq_n_f32(s1, vextq_f32(x0, x1, 2), k2);
                s1 = vfmaq_n_f32(s1, vextq_f32(x0, x1, 3), k3);
                s1 = vfmaq_n_f32(s1, x1, k4);
                s1 = vfmaq_n_f32(s1, vextq_f32(x1, x2, 1), k5);
                s1 = vfmaq_n_f32(s1, vextq_f32(x1, x2, 2), k6);
                s1 = vfmaq_n_f32(s1, vextq_f32(x1, x2, 3), k7);
                s1 = vfmaq_n_f32(s1, x2, k8);
                s1 = vfmaq_n_f32(s1, vextq_f32(x2, x3, 1), k9);
                s1 = vfmaq_n_f32(s1, vextq_f32(x2, x3, 2), k10);
                /* Independent part: C*s1 - M[9..4]*y[n-10..n-5] */
                acc = vmulq_laneq_f32(vc0, s1, 0);
                acc = vfmaq_laneq_f32(acc, vc1, s1, 1);
                acc = vfmaq_laneq_f32(acc, vc2, s1, 2);
                acc = vfmaq_laneq_f32(acc, vc3, s1, 3);
                acc = vfmsq_laneq_f32(acc, vm[9], y2, 2);
                acc = vfmsq_laneq_f32(acc, vm[8], y2, 3);
                acc = vfmsq_laneq_f32(acc, vm[7], y1, 0);
                acc = vfmsq_laneq_f32(acc, vm[6], y1, 1);
                acc = vfmsq_laneq_f32(acc, vm[5], y1, 2);
                acc = vfmsq_laneq_f32(acc, vm[4], y1, 3);
                /* Short critical path on y0: 2 parallel FMAs + 1 add + 1 sub */
                p01 = vfmaq_laneq_f32(vmulq_laneq_f32(vm[3], y0, 0), vm[2], y0, 1);
                p23 = vfmaq_laneq_f32(vmulq_laneq_f32(vm[1], y0, 2), vm[0], y0, 3);
                {
                    float32x4_t const yn = vsubq_f32(acc, vaddq_f32(p01, p23));
                    vst1q_f32(output, yn);
                    y2 = y1; y1 = y0; y0 = yn;
                }
                x0 = x1; x1 = x2; x2 = x3;
                input += 4;
                output += 4;
                nSamples -= 4;
            }
        }
    }
#endif
    while (nSamples--) {
        YULE_SAMPLE(input, output, kernel, output[0]);
        ++output;
        ++input;
    }
}

static Float_t
filterButterSum(const Float_t * input, Float_t * output, size_t nSamples, const Float_t * const kernel)
{
    Float_t const k0 = kernel[0], k1 = kernel[1], k2 = kernel[2], k3 = kernel[3], k4 = kernel[4];
    double  sum = 0.0;
#if defined(GA_NEON) && defined(__aarch64__)
    if (sizeof(Float_t) == 4 && nSamples >= 4) {
        float const a1 = k3, a2 = k1;
        float   C[4][4], M[4][2];
        int     r, j, m;
        for (r = 0; r < 4; r++) {
            for (m = 0; m < 4; m++) C[r][m] = (m == r) ? 1.0f : 0.0f;
            M[r][0] = M[r][1] = 0.0f;
            for (j = 1; j <= 2; j++) {
                float const aj = (j == 1) ? a1 : a2;
                if (r - j >= 0) {
                    for (m = 0; m <= r - j; m++) C[r][m] -= aj * C[r - j][m];
                    M[r][0] -= aj * M[r - j][0];
                    M[r][1] -= aj * M[r - j][1];
                }
                else
                    M[r][j - r - 1] += aj;
            }
        }
        {
            float const c0a[4] = { C[0][0], C[1][0], C[2][0], C[3][0] };
            float const c1a[4] = { 0.0f,    C[1][1], C[2][1], C[3][1] };
            float const c2a[4] = { 0.0f,    0.0f,    C[2][2], C[3][2] };
            float const c3a[4] = { 0.0f,    0.0f,    0.0f,    C[3][3] };
            float const m0a[4] = { M[0][0], M[1][0], M[2][0], M[3][0] };
            float const m1a[4] = { M[0][1], M[1][1], M[2][1], M[3][1] };
            float32x4_t const vc0 = vld1q_f32(c0a), vc1 = vld1q_f32(c1a);
            float32x4_t const vc2 = vld1q_f32(c2a), vc3 = vld1q_f32(c3a);
            float32x4_t const vm0 = vld1q_f32(m0a), vm1 = vld1q_f32(m1a);
            float const y0_init[4] = { 0.0f, 0.0f, output[-2], output[-1] };
            float32x4_t y0 = vld1q_f32(y0_init);
            float32x4_t x_prev = vld1q_f32(input - 4);
            float64x2_t vsum0 = vdupq_n_f64(0.0), vsum1 = vdupq_n_f64(0.0);
            while (nSamples >= 4) {
                float32x4_t const x_cur = vld1q_f32(input);
                float32x4_t const xm2 = vextq_f32(x_prev, x_cur, 2);
                float32x4_t const xm1 = vextq_f32(x_prev, x_cur, 3);
                float32x4_t const s1 = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(xm2, k0), xm1, k2), x_cur, k4);
                float32x4_t acc = vmulq_laneq_f32(vc0, s1, 0);
                float32x4_t p, yn;
                acc = vfmaq_laneq_f32(acc, vc1, s1, 1);
                acc = vfmaq_laneq_f32(acc, vc2, s1, 2);
                acc = vfmaq_laneq_f32(acc, vc3, s1, 3);
                p = vfmaq_laneq_f32(vmulq_laneq_f32(vm1, y0, 2), vm0, y0, 3);
                yn = vsubq_f32(acc, p);
                vst1q_f32(output, yn);
                {
                    float64x2_t const dlo = vcvt_f64_f32(vget_low_f32(yn));
                    float64x2_t const dhi = vcvt_high_f64_f32(yn);
                    vsum0 = vfmaq_f64(vsum0, dlo, dlo);
                    vsum1 = vfmaq_f64(vsum1, dhi, dhi);
                }
                y0 = yn;
                x_prev = x_cur;
                input += 4;
                output += 4;
                nSamples -= 4;
            }
            sum = vaddvq_f64(vaddq_f64(vsum0, vsum1));
        }
    }
#endif
    {
        Float_t xm2 = input[-2], xm1 = input[-1], ym2 = output[-2], ym1 = output[-1];
        while (nSamples--) {
            Float_t const x0 = *input++;
            Float_t const y0 = (xm2 * k0 + xm1 * k2 + x0 * k4) - (ym2 * k1 + ym1 * k3);
            *output++ = y0;
            sum += (double) (y0 * y0);
            xm2 = xm1; xm1 = x0;
            ym2 = ym1; ym1 = y0;
        }
    }
    return (Float_t) sum;
}

/**
 * \internal
 * \brief Runs the Yule filter over both channels of stereo input in one loop.
 */
static void
filterYule2(const Float_t * inl, const Float_t * inr, Float_t * outl, Float_t * outr,
            size_t nSamples, const Float_t * const kernel)
{
#if defined(GA_NEON) && defined(__aarch64__)
    if (sizeof(Float_t) == 4 && nSamples >= 6) {
        float const k0 = kernel[0], k1 = kernel[1], k2 = kernel[2], k3 = kernel[3];
        float const k4 = kernel[4], k5 = kernel[5], k6 = kernel[6], k7 = kernel[7];
        float const k8 = kernel[8], k9 = kernel[9], k10 = kernel[10];
        float   a[10];
        float   C[4][4], M[4][10];
        int     r, j, m;
        for (j = 0; j < 10; j++)
            a[j] = kernel[20 - j];
        for (r = 0; r < 4; r++) {
            for (m = 0; m < 4; m++) C[r][m] = (m == r) ? 1.0f : 0.0f;
            for (j = 0; j < 10; j++) M[r][j] = 0.0f;
            for (j = 1; j <= 10; j++) {
                float const aj = a[j - 1];
                if (r - j >= 0) {
                    for (m = 0; m <= r - j; m++) C[r][m] -= aj * C[r - j][m];
                    for (m = 0; m < 10; m++) M[r][m] -= aj * M[r - j][m];
                }
                else
                    M[r][j - r - 1] += aj;
            }
        }
        {
            float const c0a[4] = { C[0][0], C[1][0], C[2][0], C[3][0] };
            float const c1a[4] = { 0.0f,    C[1][1], C[2][1], C[3][1] };
            float const c2a[4] = { 0.0f,    0.0f,    C[2][2], C[3][2] };
            float const c3a[4] = { 0.0f,    0.0f,    0.0f,    C[3][3] };
            float32x4_t const vc0 = vld1q_f32(c0a), vc1 = vld1q_f32(c1a);
            float32x4_t const vc2 = vld1q_f32(c2a), vc3 = vld1q_f32(c3a);
            float32x4_t vm[10];
            for (j = 0; j < 10; j++) {
                float const mj[4] = { M[0][j], M[1][j], M[2][j], M[3][j] };
                vm[j] = vld1q_f32(mj);
            }
            float const yl2_init[4] = { 0.0f, 0.0f, outl[-10], outl[-9] };
            float const yr2_init[4] = { 0.0f, 0.0f, outr[-10], outr[-9] };
            float32x4_t yl2 = vld1q_f32(yl2_init), yl1 = vld1q_f32(outl - 8), yl0 = vld1q_f32(outl - 4);
            float32x4_t yr2 = vld1q_f32(yr2_init), yr1 = vld1q_f32(outr - 8), yr0 = vld1q_f32(outr - 4);
            float32x4_t xl0 = vld1q_f32(inl - 10), xl1 = vld1q_f32(inl - 6), xl2 = vld1q_f32(inl - 2);
            float32x4_t xr0 = vld1q_f32(inr - 10), xr1 = vld1q_f32(inr - 6), xr2 = vld1q_f32(inr - 2);
            while (nSamples >= 6) {
                float32x4_t const xl3 = vld1q_f32(inl + 2);
                float32x4_t const xr3 = vld1q_f32(inr + 2);
                float32x4_t sl = vmulq_n_f32(xl0, k0), sr = vmulq_n_f32(xr0, k0);
                float32x4_t accl, accr, pl01, pl23, pr01, pr23;
                sl = vfmaq_n_f32(sl, vextq_f32(xl0, xl1, 1), k1);
                sr = vfmaq_n_f32(sr, vextq_f32(xr0, xr1, 1), k1);
                sl = vfmaq_n_f32(sl, vextq_f32(xl0, xl1, 2), k2);
                sr = vfmaq_n_f32(sr, vextq_f32(xr0, xr1, 2), k2);
                sl = vfmaq_n_f32(sl, vextq_f32(xl0, xl1, 3), k3);
                sr = vfmaq_n_f32(sr, vextq_f32(xr0, xr1, 3), k3);
                sl = vfmaq_n_f32(sl, xl1, k4);
                sr = vfmaq_n_f32(sr, xr1, k4);
                sl = vfmaq_n_f32(sl, vextq_f32(xl1, xl2, 1), k5);
                sr = vfmaq_n_f32(sr, vextq_f32(xr1, xr2, 1), k5);
                sl = vfmaq_n_f32(sl, vextq_f32(xl1, xl2, 2), k6);
                sr = vfmaq_n_f32(sr, vextq_f32(xr1, xr2, 2), k6);
                sl = vfmaq_n_f32(sl, vextq_f32(xl1, xl2, 3), k7);
                sr = vfmaq_n_f32(sr, vextq_f32(xr1, xr2, 3), k7);
                sl = vfmaq_n_f32(sl, xl2, k8);
                sr = vfmaq_n_f32(sr, xr2, k8);
                sl = vfmaq_n_f32(sl, vextq_f32(xl2, xl3, 1), k9);
                sr = vfmaq_n_f32(sr, vextq_f32(xr2, xr3, 1), k9);
                sl = vfmaq_n_f32(sl, vextq_f32(xl2, xl3, 2), k10);
                sr = vfmaq_n_f32(sr, vextq_f32(xr2, xr3, 2), k10);
                accl = vmulq_laneq_f32(vc0, sl, 0); accr = vmulq_laneq_f32(vc0, sr, 0);
                accl = vfmaq_laneq_f32(accl, vc1, sl, 1); accr = vfmaq_laneq_f32(accr, vc1, sr, 1);
                accl = vfmaq_laneq_f32(accl, vc2, sl, 2); accr = vfmaq_laneq_f32(accr, vc2, sr, 2);
                accl = vfmaq_laneq_f32(accl, vc3, sl, 3); accr = vfmaq_laneq_f32(accr, vc3, sr, 3);
                accl = vfmsq_laneq_f32(accl, vm[9], yl2, 2); accr = vfmsq_laneq_f32(accr, vm[9], yr2, 2);
                accl = vfmsq_laneq_f32(accl, vm[8], yl2, 3); accr = vfmsq_laneq_f32(accr, vm[8], yr2, 3);
                accl = vfmsq_laneq_f32(accl, vm[7], yl1, 0); accr = vfmsq_laneq_f32(accr, vm[7], yr1, 0);
                accl = vfmsq_laneq_f32(accl, vm[6], yl1, 1); accr = vfmsq_laneq_f32(accr, vm[6], yr1, 1);
                accl = vfmsq_laneq_f32(accl, vm[5], yl1, 2); accr = vfmsq_laneq_f32(accr, vm[5], yr1, 2);
                accl = vfmsq_laneq_f32(accl, vm[4], yl1, 3); accr = vfmsq_laneq_f32(accr, vm[4], yr1, 3);
                pl01 = vfmaq_laneq_f32(vmulq_laneq_f32(vm[3], yl0, 0), vm[2], yl0, 1);
                pl23 = vfmaq_laneq_f32(vmulq_laneq_f32(vm[1], yl0, 2), vm[0], yl0, 3);
                pr01 = vfmaq_laneq_f32(vmulq_laneq_f32(vm[3], yr0, 0), vm[2], yr0, 1);
                pr23 = vfmaq_laneq_f32(vmulq_laneq_f32(vm[1], yr0, 2), vm[0], yr0, 3);
                {
                    float32x4_t const ynl = vsubq_f32(accl, vaddq_f32(pl01, pl23));
                    float32x4_t const ynr = vsubq_f32(accr, vaddq_f32(pr01, pr23));
                    vst1q_f32(outl, ynl);
                    vst1q_f32(outr, ynr);
                    yl2 = yl1; yl1 = yl0; yl0 = ynl;
                    yr2 = yr1; yr1 = yr0; yr0 = ynr;
                }
                xl0 = xl1; xl1 = xl2; xl2 = xl3;
                xr0 = xr1; xr1 = xr2; xr2 = xr3;
                inl += 4; inr += 4;
                outl += 4; outr += 4;
                nSamples -= 4;
            }
        }
    }
#endif
    while (nSamples--) {
        Float_t l, r;
        YULE_SAMPLE(inl, outl, kernel, l);
        YULE_SAMPLE(inr, outr, kernel, r);
        outl[0] = l;
        outr[0] = r;
        ++outl;
        ++outr;
        ++inl;
        ++inr;
    }
}

/**
 * \internal
 * \brief Runs the Butterworth filter and accumulates L/R squared sums in one pass.
 */
static void
filterButter2Sum(const Float_t * inl, const Float_t * inr, Float_t * outl, Float_t * outr,
                 size_t nSamples, const Float_t * const kernel, double *sum_l_out, double *sum_r_out)
{
    Float_t const k0 = kernel[0], k1 = kernel[1], k2 = kernel[2], k3 = kernel[3], k4 = kernel[4];
    double  sl = 0.0, sr = 0.0;
#if defined(GA_NEON) && defined(__aarch64__)
    if (sizeof(Float_t) == 4 && nSamples >= 4) {
        float const a1 = k3, a2 = k1;
        float   C[4][4], M[4][2];
        int     r, j, m;
        for (r = 0; r < 4; r++) {
            for (m = 0; m < 4; m++) C[r][m] = (m == r) ? 1.0f : 0.0f;
            M[r][0] = M[r][1] = 0.0f;
            for (j = 1; j <= 2; j++) {
                float const aj = (j == 1) ? a1 : a2;
                if (r - j >= 0) {
                    for (m = 0; m <= r - j; m++) C[r][m] -= aj * C[r - j][m];
                    M[r][0] -= aj * M[r - j][0];
                    M[r][1] -= aj * M[r - j][1];
                }
                else
                    M[r][j - r - 1] += aj;
            }
        }
        {
            float const c0a[4] = { C[0][0], C[1][0], C[2][0], C[3][0] };
            float const c1a[4] = { 0.0f,    C[1][1], C[2][1], C[3][1] };
            float const c2a[4] = { 0.0f,    0.0f,    C[2][2], C[3][2] };
            float const c3a[4] = { 0.0f,    0.0f,    0.0f,    C[3][3] };
            float const m0a[4] = { M[0][0], M[1][0], M[2][0], M[3][0] };
            float const m1a[4] = { M[0][1], M[1][1], M[2][1], M[3][1] };
            float32x4_t const vc0 = vld1q_f32(c0a), vc1 = vld1q_f32(c1a);
            float32x4_t const vc2 = vld1q_f32(c2a), vc3 = vld1q_f32(c3a);
            float32x4_t const vm0 = vld1q_f32(m0a), vm1 = vld1q_f32(m1a);
            float const yl0_init[4] = { 0.0f, 0.0f, outl[-2], outl[-1] };
            float const yr0_init[4] = { 0.0f, 0.0f, outr[-2], outr[-1] };
            float32x4_t yl0 = vld1q_f32(yl0_init), yr0 = vld1q_f32(yr0_init);
            float32x4_t xlp = vld1q_f32(inl - 4), xrp = vld1q_f32(inr - 4);
            float64x2_t vsl0 = vdupq_n_f64(0.0), vsl1 = vdupq_n_f64(0.0);
            float64x2_t vsr0 = vdupq_n_f64(0.0), vsr1 = vdupq_n_f64(0.0);
            while (nSamples >= 4) {
                float32x4_t const xlc = vld1q_f32(inl), xrc = vld1q_f32(inr);
                float32x4_t const sl1 = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(vextq_f32(xlp, xlc, 2), k0), vextq_f32(xlp, xlc, 3), k2), xlc, k4);
                float32x4_t const sr1 = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(vextq_f32(xrp, xrc, 2), k0), vextq_f32(xrp, xrc, 3), k2), xrc, k4);
                float32x4_t accl = vmulq_laneq_f32(vc0, sl1, 0), accr = vmulq_laneq_f32(vc0, sr1, 0);
                float32x4_t pl, pr, ynl, ynr;
                accl = vfmaq_laneq_f32(accl, vc1, sl1, 1); accr = vfmaq_laneq_f32(accr, vc1, sr1, 1);
                accl = vfmaq_laneq_f32(accl, vc2, sl1, 2); accr = vfmaq_laneq_f32(accr, vc2, sr1, 2);
                accl = vfmaq_laneq_f32(accl, vc3, sl1, 3); accr = vfmaq_laneq_f32(accr, vc3, sr1, 3);
                pl = vfmaq_laneq_f32(vmulq_laneq_f32(vm1, yl0, 2), vm0, yl0, 3);
                pr = vfmaq_laneq_f32(vmulq_laneq_f32(vm1, yr0, 2), vm0, yr0, 3);
                ynl = vsubq_f32(accl, pl);
                ynr = vsubq_f32(accr, pr);
                vst1q_f32(outl, ynl);
                vst1q_f32(outr, ynr);
                {
                    float64x2_t const dllo = vcvt_f64_f32(vget_low_f32(ynl));
                    float64x2_t const dlhi = vcvt_high_f64_f32(ynl);
                    float64x2_t const drlo = vcvt_f64_f32(vget_low_f32(ynr));
                    float64x2_t const drhi = vcvt_high_f64_f32(ynr);
                    vsl0 = vfmaq_f64(vsl0, dllo, dllo); vsl1 = vfmaq_f64(vsl1, dlhi, dlhi);
                    vsr0 = vfmaq_f64(vsr0, drlo, drlo); vsr1 = vfmaq_f64(vsr1, drhi, drhi);
                }
                yl0 = ynl; yr0 = ynr;
                xlp = xlc; xrp = xrc;
                inl += 4; inr += 4; outl += 4; outr += 4;
                nSamples -= 4;
            }
            sl = vaddvq_f64(vaddq_f64(vsl0, vsl1));
            sr = vaddvq_f64(vaddq_f64(vsr0, vsr1));
        }
    }
#endif
    {
        Float_t xml2 = inl[-2], xml1 = inl[-1], yml2 = outl[-2], yml1 = outl[-1];
        Float_t xmr2 = inr[-2], xmr1 = inr[-1], ymr2 = outr[-2], ymr1 = outr[-1];
        while (nSamples--) {
            Float_t const xl = *inl++, xr = *inr++;
            Float_t const yl = (xml2 * k0 + xml1 * k2 + xl * k4) - (yml2 * k1 + yml1 * k3);
            Float_t const yr = (xmr2 * k0 + xmr1 * k2 + xr * k4) - (ymr2 * k1 + ymr1 * k3);
            *outl++ = yl;
            *outr++ = yr;
            sl += (double) (yl * yl);
            sr += (double) (yr * yr);
            xml2 = xml1; xml1 = xl; yml2 = yml1; yml1 = yl;
            xmr2 = xmr1; xmr1 = xr; ymr2 = ymr1; ymr1 = yr;
        }
        *sum_l_out = sl;
        *sum_r_out = sr;
    }
}



static int ResetSampleFrequency(replaygain_t * rgData, long samplefreq);

/* returns a INIT_GAIN_ANALYSIS_OK if successful, INIT_GAIN_ANALYSIS_ERROR if not */

int
ResetSampleFrequency(replaygain_t * rgData, long samplefreq)
{
    /* zero out initial values, only first MAX_ORDER values */
    memset(rgData->linprebuf, 0, MAX_ORDER * sizeof(*rgData->linprebuf));
    memset(rgData->rinprebuf, 0, MAX_ORDER * sizeof(*rgData->rinprebuf));
    memset(rgData->lstepbuf,  0, MAX_ORDER * sizeof(*rgData->lstepbuf));
    memset(rgData->rstepbuf,  0, MAX_ORDER * sizeof(*rgData->rstepbuf));
    memset(rgData->loutbuf,   0, MAX_ORDER * sizeof(*rgData->loutbuf));
    memset(rgData->routbuf,   0, MAX_ORDER * sizeof(*rgData->routbuf));

    switch ((int) (samplefreq)) {
    case 48000:
        rgData->freqindex = 0;
        break;
    case 44100:
        rgData->freqindex = 1;
        break;
    case 32000:
        rgData->freqindex = 2;
        break;
    case 24000:
        rgData->freqindex = 3;
        break;
    case 22050:
        rgData->freqindex = 4;
        break;
    case 16000:
        rgData->freqindex = 5;
        break;
    case 12000:
        rgData->freqindex = 6;
        break;
    case 11025:
        rgData->freqindex = 7;
        break;
    case 8000:
        rgData->freqindex = 8;
        break;
    default:
        return INIT_GAIN_ANALYSIS_ERROR;
    }

    rgData->sampleWindow =
        (samplefreq * RMS_WINDOW_TIME_NUMERATOR + RMS_WINDOW_TIME_DENOMINATOR -
         1) / RMS_WINDOW_TIME_DENOMINATOR;

    rgData->lsum = 0.;
    rgData->rsum = 0.;
    rgData->totsamp = 0;

    memset(rgData->A, 0, sizeof(rgData->A));

    return INIT_GAIN_ANALYSIS_OK;
}

int
InitGainAnalysis(replaygain_t * rgData, long samplefreq)
{
    if (ResetSampleFrequency(rgData, samplefreq) != INIT_GAIN_ANALYSIS_OK) {
        return INIT_GAIN_ANALYSIS_ERROR;
    }

    rgData->linpre = rgData->linprebuf + MAX_ORDER;
    rgData->rinpre = rgData->rinprebuf + MAX_ORDER;
    rgData->lstep = rgData->lstepbuf + MAX_ORDER;
    rgData->rstep = rgData->rstepbuf + MAX_ORDER;
    rgData->lout = rgData->loutbuf + MAX_ORDER;
    rgData->rout = rgData->routbuf + MAX_ORDER;

    return INIT_GAIN_ANALYSIS_OK;
}

/* returns GAIN_ANALYSIS_OK if successful, GAIN_ANALYSIS_ERROR if not */

int
AnalyzeSamples(replaygain_t * rgData, const Float_t * left_samples, const Float_t * right_samples,
               size_t num_samples, int num_channels)
{
    const Float_t *curleft;
    const Float_t *curright;
    long    batchsamples;
    long    cursamples;
    long    cursamplepos;
    double  sum_l, sum_r;

    if (num_samples == 0)
        return GAIN_ANALYSIS_OK;

    cursamplepos = 0;
    batchsamples = (long) num_samples;

    switch (num_channels) {
    case 1:
        right_samples = left_samples;
        break;
    case 2:
        break;
    default:
        return GAIN_ANALYSIS_ERROR;
    }

    if (num_samples < MAX_ORDER) {
        memcpy(rgData->linprebuf + MAX_ORDER, left_samples, num_samples * sizeof(Float_t));
        memcpy(rgData->rinprebuf + MAX_ORDER, right_samples, num_samples * sizeof(Float_t));
    }
    else {
        memcpy(rgData->linprebuf + MAX_ORDER, left_samples, MAX_ORDER * sizeof(Float_t));
        memcpy(rgData->rinprebuf + MAX_ORDER, right_samples, MAX_ORDER * sizeof(Float_t));
    }

    while (batchsamples > 0) {
        cursamples = batchsamples > rgData->sampleWindow - rgData->totsamp ?
            rgData->sampleWindow - rgData->totsamp : batchsamples;
        if (cursamplepos < MAX_ORDER) {
            curleft = rgData->linpre + cursamplepos;
            curright = rgData->rinpre + cursamplepos;
            if (cursamples > MAX_ORDER - cursamplepos)
                cursamples = MAX_ORDER - cursamplepos;
        }
        else {
            curleft = left_samples + cursamplepos;
            curright = right_samples + cursamplepos;
        }

        if (num_channels == 2) {
            filterYule2(curleft, curright, rgData->lstep + rgData->totsamp,
                        rgData->rstep + rgData->totsamp, cursamples, ABYule[rgData->freqindex]);
            filterButter2Sum(rgData->lstep + rgData->totsamp, rgData->rstep + rgData->totsamp,
                             rgData->lout + rgData->totsamp, rgData->rout + rgData->totsamp,
                             cursamples, ABButter[rgData->freqindex], &sum_l, &sum_r);
        }
        else {
            /* Mono is filtered once. Both sums then take the left result. */
            YULE_FILTER(curleft, rgData->lstep + rgData->totsamp, cursamples,
                        ABYule[rgData->freqindex]);
            sum_l = (double) filterButterSum(rgData->lstep + rgData->totsamp, rgData->lout + rgData->totsamp,
                                             cursamples, ABButter[rgData->freqindex]);
            sum_r = sum_l;
        }
        rgData->lsum += sum_l;
        rgData->rsum += sum_r;

        batchsamples -= cursamples;
        cursamplepos += cursamples;
        rgData->totsamp += cursamples;
        if (rgData->totsamp == rgData->sampleWindow) { /* Get the Root Mean Square (RMS) for this set of samples */
            double const val =
                STEPS_per_dB * 10. * log10((rgData->lsum + rgData->rsum) / rgData->totsamp * 0.5 +
                                           1.e-37);
            size_t  ival = (val <= 0) ? 0 : (size_t) val;
            if (ival >= sizeof(rgData->A) / sizeof(*(rgData->A)))
                ival = sizeof(rgData->A) / sizeof(*(rgData->A)) - 1;
            rgData->A[ival]++;
            rgData->lsum = rgData->rsum = 0.;
            memmove(rgData->loutbuf, rgData->loutbuf + rgData->totsamp,
                    MAX_ORDER * sizeof(Float_t));
            memmove(rgData->routbuf, rgData->routbuf + rgData->totsamp,
                    MAX_ORDER * sizeof(Float_t));
            memmove(rgData->lstepbuf, rgData->lstepbuf + rgData->totsamp,
                    MAX_ORDER * sizeof(Float_t));
            memmove(rgData->rstepbuf, rgData->rstepbuf + rgData->totsamp,
                    MAX_ORDER * sizeof(Float_t));
            rgData->totsamp = 0;
        }
        if (rgData->totsamp > rgData->sampleWindow) /* somehow I really screwed up: Error in programming! Contact author about totsamp > sampleWindow */
            return GAIN_ANALYSIS_ERROR;
    }
    if (num_samples < MAX_ORDER) {
        memmove(rgData->linprebuf, rgData->linprebuf + num_samples,
                (MAX_ORDER - num_samples) * sizeof(Float_t));
        memmove(rgData->rinprebuf, rgData->rinprebuf + num_samples,
                (MAX_ORDER - num_samples) * sizeof(Float_t));
        memcpy(rgData->linprebuf + MAX_ORDER - num_samples, left_samples,
               num_samples * sizeof(Float_t));
        memcpy(rgData->rinprebuf + MAX_ORDER - num_samples, right_samples,
               num_samples * sizeof(Float_t));
    }
    else {
        memcpy(rgData->linprebuf, left_samples + num_samples - MAX_ORDER,
               MAX_ORDER * sizeof(Float_t));
        memcpy(rgData->rinprebuf, right_samples + num_samples - MAX_ORDER,
               MAX_ORDER * sizeof(Float_t));
    }

    return GAIN_ANALYSIS_OK;
}


static  Float_t
analyzeResult(uint32_t const *Array, size_t len)
{
    uint32_t elems;
    uint32_t upper;
    uint32_t sum;
    size_t  i;

    elems = 0;
    for (i = 0; i < len; i++)
        elems += Array[i];
    if (elems == 0)
        return GAIN_NOT_ENOUGH_SAMPLES;

    upper = (uint32_t) ceil(elems * (1. - RMS_PERCENTILE));
    sum = 0;
    for (i = len; i-- > 0;) {
        sum += Array[i];
        if (sum >= upper) {
            break;
        }
    }

    return (Float_t) ((Float_t) PINK_REF - (Float_t) i / (Float_t) STEPS_per_dB);
}


Float_t
GetTitleGain(replaygain_t * rgData)
{
    Float_t retval;
    unsigned int i;

    retval = analyzeResult(rgData->A, sizeof(rgData->A) / sizeof(*(rgData->A)));

    for (i = 0; i < sizeof(rgData->A) / sizeof(*(rgData->A)); i++) {
        rgData->A[i] = 0;
    }

    for (i = 0; i < MAX_ORDER; i++)
        rgData->linprebuf[i] = rgData->lstepbuf[i]
            = rgData->loutbuf[i]
            = rgData->rinprebuf[i]
            = rgData->rstepbuf[i]
            = rgData->routbuf[i] = 0.f;

    rgData->totsamp = 0;
    rgData->lsum = rgData->rsum = 0.;
    return retval;
}

/* end of gain_analysis.c */
