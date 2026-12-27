// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Foundation/Foundation.h>
@protocol MLFeatureProvider;

#ifdef __cplusplus
/* Compact selector 0x13 form shared only by the app and the daemon.
 * The kernel forwards the prefix as usual. A response must acknowledge
 * the tag and generation after receiving a fresh DSP reply. */
struct BanSessionEval {
    uint32_t fields[0x460/4];
    uint32_t tag, inputBytes, outputBytes, generation;
};
enum { BAN_SESSION_TAG = 0x42534531U };
static_assert(sizeof(BanSessionEval)==0x470);
#endif

NS_ASSUME_NONNULL_BEGIN

/* Optional synchronous client for stateless, fixed-shape FP16 ML Programs
 * with a single sparse chain. Keep one session per model. Returns nil on
 * an unsupported model or lost daemon. Callers can use their MLModel then. */
@interface BaldurANESession : NSObject
+ (nullable instancetype)sessionWithModelURL:(NSURL *)url error:(NSError **)error;
- (nullable id<MLFeatureProvider>)predictionFromFeatures:(id<MLFeatureProvider>)features
                                                  error:(NSError **)error;
- (instancetype)init NS_UNAVAILABLE;
@end

NS_ASSUME_NONNULL_END
