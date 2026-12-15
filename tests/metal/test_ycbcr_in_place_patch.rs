// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercises the exact production YCbCrInPlace conversion-word and sampler-masking methods
// extracted from userland/metal/patches/ycbcr-in-place-codes-and-read.patch.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum YCbCrRange {
    Video,
    Full,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum YCbCrMatrix {
    Bt601,
    Bt709,
    Bt2020,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct YCbCrPlanesSampler {
    conversion: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct YCbCrInPlace {
    words: [u32; 8],
    planes_image: bool,
}

impl YCbCrInPlace {
    const CONVERSION: usize = 6;

    fn make(bits: u32, range: YCbCrRange, matrix: YCbCrMatrix, codes: bool, planes_image: bool) -> Self {
        let mut words = [0u32; 8];
        words[Self::CONVERSION] = conversion_word(bits, range, matrix, codes);
        Self { words, planes_image }
    }
}

include!(env!("YCBCR_IN_PLACE_PATCH"));

#[test]
fn converted_vs_codes_bit11_and_sampler_mask() {
    for bits in [8u32, 10] {
        for range in [YCbCrRange::Video, YCbCrRange::Full] {
            for matrix in [YCbCrMatrix::Bt601, YCbCrMatrix::Bt709, YCbCrMatrix::Bt2020] {
                let conv = YCbCrInPlace::make(bits, range, matrix, false, true);
                let codes = YCbCrInPlace::make(bits, range, matrix, true, true);

                assert!(!conv.is_codes());
                assert!(codes.is_codes());
                assert_eq!(conv.words[YCbCrInPlace::CONVERSION] & (1 << 11), 0);
                assert_ne!(codes.words[YCbCrInPlace::CONVERSION] & (1 << 11), 0);

                // sampler() must mask off bit 11 so YCbCrPlanesSampler keys never leak the codes flag.
                assert_eq!(conv.sampler(), codes.sampler());
                assert_eq!(codes.sampler().conversion & (1 << 11), 0);

                // Converted formats expose planes_sampler when planes_image is set; codes formats never do.
                assert_eq!(conv.planes_sampler(), Some(conv.sampler()));
                assert_eq!(codes.planes_sampler(), None);

                let conv_no_img = YCbCrInPlace::make(bits, range, matrix, false, false);
                assert_eq!(conv_no_img.planes_sampler(), None);
            }
        }
    }
}
