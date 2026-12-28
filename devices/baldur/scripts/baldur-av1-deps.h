// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef BALDUR_AV1_DEPS_H
#define BALDUR_AV1_DEPS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t length, changed, candidates, samples;
    unsigned tracks;
} BaldurAv1Map;

// Borrow a private, copy-on-write view. NULL on success, static error string
// on failure. The caller must close the successful mapping exactly once.
const char *baldur_av1_map(const char *path, BaldurAv1Map *out);
void baldur_av1_unmap(BaldurAv1Map *file);

#ifdef __OBJC__
#import <AVFoundation/AVFoundation.h>
@interface BaldurAv1Source : NSObject <AVAssetResourceLoaderDelegate> {
    BaldurAv1Map _map;
}
- (AVPlayerItem *)itemAtPath:(const char *)path;
@end
#endif
#endif
