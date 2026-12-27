// SPDX-License-Identifier: BSD-2-Clause-Patent
// Paired end-to-end CoreML prediction timings. Each backend receives the
// same input, warm-up count, sample count and output validation per round.
#import <CoreML/CoreML.h>
#import "BaldurANESession.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <vector>

static MLModel *openModel(NSURL *url, MLComputeUnits units, NSError **error) {
    MLModelConfiguration *config=[MLModelConfiguration new];
    config.computeUnits=units;
    return [MLModel modelWithContentsOfURL:url configuration:config error:error];
}

static bool readOutput(id<MLFeatureProvider> provider, bool head, std::vector<float> &out) {
    for (int j=1; j<=(head ? 8 : 1); ++j) {
        NSString *key=head ? [NSString stringWithFormat:@"logits%d",j] : @"y";
        MLMultiArray *a=[provider featureValueForName:key].multiArrayValue;
        if (!a || a.count!=(head ? 16032 : 8192)) return false;
        for (NSInteger i=0; i<a.count; ++i) {
            float f=a[i].floatValue;
            if (!std::isfinite(f)) return false;
            out.push_back(f);
        }
    }
    return true;
}

int main(int argc, char **argv) {
    const bool automatic=argc==6 && !strcmp(argv[5],"default");
    if (argc<3 || (argc>5 && !automatic) || (automatic && !strcmp(argv[1],"session")) ||
        (strcmp(argv[1],"head") && strcmp(argv[1],"mlp") && strcmp(argv[1],"session"))) {
        fprintf(stderr,"usage: baldur-ane-compare head|mlp|session MODEL.mlmodelc [rounds] [fixed|scale|vary] [default]\n");
        return 1;
    }
    @autoreleasepool {
        const bool head=!strcmp(argv[1],"head"), session=!strcmp(argv[1],"session");
        const int rounds=argc>3 ? atoi(argv[3]) : 12, samples=head ? 21 : 101;
        const char *pattern=argc>4 ? argv[4] : "vary";
        if (rounds<=0 || (strcmp(pattern,"fixed") && strcmp(pattern,"scale") && strcmp(pattern,"vary"))) return 1;
        NSURL *url=[NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[2]]];
        NSError *error=nil;
        id models[2];
        models[0]=openModel(url,MLComputeUnitsCPUOnly,&error);
        if (session) models[1]=[BaldurANESession sessionWithModelURL:url error:&error];
        // Leave device selection entirely to CoreML. Confirm the actual
        // backend separately using the device's evaluation counters.
        else if (automatic) models[1]=[MLModel modelWithContentsOfURL:url error:&error];
        else models[1]=openModel(url,MLComputeUnitsCPUAndNeuralEngine,&error);
        if (!models[0] || !models[1]) { NSLog(@"load failed %@",error); return 2; }
        MLMultiArray *x=[[MLMultiArray alloc] initWithShape:head ? @[@1,@1,@3072] : @[@64,@256]
                                                 dataType:MLMultiArrayDataTypeFloat16 error:&error];
        if (!x) return 2;
        auto *input=[[MLDictionaryFeatureProvider alloc] initWithDictionary:@{head ? @"hidden_states" : @"x":x}
                                                                      error:&error];
        if (!input) return 2;
        int wins=0;
        for (int r=0; r<rounds; ++r) @autoreleasepool {
            const float scale=!strcmp(pattern,"fixed") ? 1.f : 1.f-0.0625f*(r%6);
            const int shift=!strcmp(pattern,"vary") ? r*5 : 0;
            auto *data=(__fp16 *)x.dataPointer;
            for (int i=0; i<x.count; ++i) {
                data[i]=head ? ((i+shift)%17-8)*.05f : ((i*7+shift)%73-36)*.03125f;
                data[i]*=scale;
            }
            double med[2];
            std::vector<float> y[2];
            for (int pass=0; pass<2; ++pass) {
                int j=(r%2)^pass;
                std::vector<double> t;
                for (int k=-3; k<samples; ++k) @autoreleasepool {
                    uint64_t start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    id<MLFeatureProvider> out=[models[j] predictionFromFeatures:input error:&error];
                    double elapsed=(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start)/1e6;
                    if (!out || error) { NSLog(@"prediction failed %@",error); return 3; }
                    if (k>=0) t.push_back(elapsed);
                    if (k==samples-1 && !readOutput(out,head,y[j])) return 4;
                }
                std::sort(t.begin(),t.end());
                med[j]=t[samples/2];
                auto peak=std::max_element(y[j].begin(),y[j].end());
                printf("round=%d %s n=%d min=%.5f p50=%.5f p90=%.5f argmax=%td v=%.6f y0=%.6f\n",
                       r,j ? (session ? "session" : automatic ? "default" : "ANE") : "CPU",samples,t.front(),med[j],
                       t[samples*9/10],peak-y[j].begin(),*peak,y[j].front());
            }
            float maxDiff=0;
            double sum=0;
            for (size_t i=0; i<y[0].size(); ++i) {
                float d=std::abs(y[0][i]-y[1][i]);
                maxDiff=std::max(maxDiff,d);
                sum+=d*d;
            }
            printf("pair=%d CPU=%.5f %s=%.5f speed=%.3f count=%zu err=%.8f rms=%.8f\n",
                   r,med[0],automatic ? "default" : "ANE",med[1],med[0]/med[1],
                   y[0].size(),maxDiff,std::sqrt(sum/y[0].size()));
            fflush(stdout);
            if (maxDiff>(head ? 0.004f : 0.002f)) return 5;
            wins+=med[1]<med[0];
        }
        printf("%s %s%s wins=%d/%d\n",argv[1],pattern,automatic ? " default" : "",wins,rounds);
    }
}
