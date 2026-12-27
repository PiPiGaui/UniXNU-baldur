// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "BaldurANESession.h"
#import <CoreML/CoreML.h>
#import "BaldurVirtAne.h"
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <cstring>
#include <initializer_list>
#include <unistd.h>

namespace {
id failure(NSError **error, NSString *reason) {
    if (error) *error=[NSError errorWithDomain:@"BaldurANE" code:1
                                     userInfo:@{NSLocalizedDescriptionKey:reason}];
    return nil;
}

IOSurfaceRef surface(size_t bytes) {
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth:@(bytes),
        (__bridge NSString *)kIOSurfaceHeight:@1,
        (__bridge NSString *)kIOSurfaceBytesPerElement:@1,
        (__bridge NSString *)kIOSurfaceBytesPerRow:@(bytes),
        (__bridge NSString *)kIOSurfaceAllocSize:@(bytes)
    });
}

size_t sizeFor(MLFeatureDescription *d) {
    MLMultiArrayConstraint *a=d.multiArrayConstraint;
    if (d.type!=MLFeatureTypeMultiArray || a.dataType!=MLMultiArrayDataTypeFloat16 ||
        a.shape.count!=2 || a.shape[0].integerValue!=64) return 0;
    NSInteger n=a.shape[1].integerValue;
    return n>0 && n%64==0 && n<=BAN_PAYLOAD_CAP/128 ? 128*n : 0;
}
}

@implementation BaldurANESession {
    id _model;
    io_connect_t _conn;
    IOSurfaceRef _in, _out;
    NSString *_input, *_output;
    NSArray<NSNumber *> *_inputShape, *_outputShape;
    size_t _nx, _ny;
    BanSessionEval _request;
    BOOL _loaded;
}

+ (instancetype)sessionWithModelURL:(NSURL *)url error:(NSError **)error {
    return [[self alloc] initWithURL:url error:error];
}

- (instancetype)initWithURL:(NSURL *)url error:(NSError **)error {
    if (!(self=[super init])) return nil;
    MLModelConfiguration *config=[MLModelConfiguration new];
    config.computeUnits=MLComputeUnitsCPUAndNeuralEngine;
    MLModel *ml=[MLModel modelWithContentsOfURL:url configuration:config error:error];
    if (!ml) return nil;
    NSDictionary *ins=ml.modelDescription.inputDescriptionsByName;
    NSDictionary *outs=ml.modelDescription.outputDescriptionsByName;
    if (ins.count!=1 || outs.count!=1 || ml.modelDescription.stateDescriptionsByName.count)
        return failure(error,@"Expected one stateless input and output");
    _input=ins.allKeys.firstObject;
    _output=outs.allKeys.firstObject;
    MLFeatureDescription *x=ins[_input], *y=outs[_output];
    if (!(_nx=sizeFor(x)) || !(_ny=sizeFor(y)))
        return failure(error,@"Expected fixed 64-row FP16 matrices");
    _inputShape=x.multiArrayConstraint.shape;
    _outputShape=y.multiArrayConstraint.shape;
    NSData *mil=[NSData dataWithContentsOfURL:[url URLByAppendingPathComponent:@"model.mil"]
                                      options:NSDataReadingMappedIfSafe error:error];
    if (!mil) return nil;
    NSData *w=[NSData dataWithContentsOfURL:[url URLByAppendingPathComponent:@"weights/weight.bin"]
                                    options:NSDataReadingMappedIfSafe error:error];
    if (!w) return nil;
    static void *framework=dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine",RTLD_NOW);
    Class desc=NSClassFromString(@"_ANEInMemoryModelDescriptor");
    Class cls=NSClassFromString(@"_ANEInMemoryModel");
    SEL make=sel_registerName("modelWithMILText:weights:optionsPlist:");
    SEL build=sel_registerName("inMemoryModelWithDescriptor:");
    if (!framework || ![desc respondsToSelector:make] || ![cls respondsToSelector:build])
        return failure(error,@"AppleNeuralEngine model API unavailable");
    NSDictionary *weights=@{@"@model_path/weights/weight.bin":@{@"offset":@0,@"data":w}};
    id spec=((id(*)(id,SEL,id,id,id))objc_msgSend)(desc,make,mil,weights,nil);
    if (spec) _model=((id(*)(id,SEL,id))objc_msgSend)(cls,build,spec);
    SEL program=sel_registerName("programHandle");
    if (![_model respondsToSelector:program])
        return failure(error,@"Failed to create ANE program");
    for (auto name:{"compileWithQoS:options:error:","loadWithQoS:options:error:"}) {
        SEL action=sel_registerName(name);
        if (![_model respondsToSelector:action]) return failure(error,@"Missing ANE model operation");
        if (!((BOOL(*)(id,SEL,uint32_t,id,NSError **))objc_msgSend)(_model,action,21U,@{},error))
            return nil;
    }
    _loaded=YES;
    uint64_t handle=((uint64_t(*)(id,SEL))objc_msgSend)(_model,program);
    io_service_t dev=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(BALDUR_ANE_SERVICE));
    if (!dev || !handle) {
        if (dev) IOObjectRelease(dev);
        return failure(error,@"BaldurANE unavailable");
    }
    auto rc=IOServiceOpen(dev,mach_task_self(),BAN_CLIENT_APP,&_conn);
    IOObjectRelease(dev);
    if (rc || !(_in=surface(_nx)) || !(_out=surface(_ny)))
        return failure(error,@"Failed to prepare ANE surfaces");
    memcpy(_request.fields,&handle,sizeof(handle));
    _request.fields[0x38/4]=21;
    _request.fields[0x3c/4]=_request.fields[0x44/4]=1;
    _request.fields[0x60/4]=IOSurfaceGetID(_in);
    _request.fields[0x260/4]=IOSurfaceGetID(_out);
    _request.tag=BAN_SESSION_TAG;
    _request.inputBytes=(uint32_t)_nx;
    _request.outputBytes=(uint32_t)_ny;
    return self;
}

- (id<MLFeatureProvider>)predictionFromFeatures:(id<MLFeatureProvider>)features error:(NSError **)error {
    MLMultiArray *a=[features featureValueForName:_input].multiArrayValue;
    if (a.dataType!=MLMultiArrayDataTypeFloat16 || ![a.shape isEqual:_inputShape] ||
        a.strides[1].integerValue!=1 || a.strides[0].integerValue!=_inputShape[1].integerValue)
        return failure(error,@"Expected a contiguous FP16 input");
    MLMultiArray *b=[[MLMultiArray alloc] initWithShape:_outputShape
                                            dataType:MLMultiArrayDataTypeFloat16 error:error];
    if (!b) return nil;
    @synchronized(self) {
        if (IOSurfaceLock(_in,0,nullptr)) return failure(error,@"Input lock failed");
        memcpy(IOSurfaceGetBaseAddress(_in),a.dataPointer,_nx);
        IOSurfaceUnlock(_in,0,nullptr);
        uint64_t reply[6]={};
        size_t bytes=0;
        kern_return_t rc;
        // The relay returns Busy before accepting a slot. Never post twice
        // after a timeout, an incomplete reply or a generation change.
        for (unsigned attempt=0;;++attempt) {
            bytes=sizeof(reply);
            rc=IOConnectCallStructMethod(_conn,0x13,&_request,sizeof(_request),reply,&bytes);
            if (rc!=kIOReturnBusy || attempt==3) break;
            usleep(20U<<attempt);
        }
        if (rc || bytes!=sizeof(reply) || reply[0]!=1 || reply[4]!=BAN_SESSION_TAG ||
            !reply[5] || (_request.generation && _request.generation!=reply[5]))
            return failure(error,[NSString stringWithFormat:@"No matching HTP reply (rc=%#x, size=%zu, status=%llu)",
                                  rc,bytes,(unsigned long long)reply[1]]);
        _request.generation=(uint32_t)reply[5];
        if (IOSurfaceLock(_out,kIOSurfaceLockReadOnly,nullptr)) return failure(error,@"Output lock failed");
        memcpy(b.dataPointer,IOSurfaceGetBaseAddress(_out),_ny);
        IOSurfaceUnlock(_out,kIOSurfaceLockReadOnly,nullptr);
    }
    return [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{_output:b} error:error];
}

- (void)dealloc {
    if (_conn) IOServiceClose(_conn);
    if (_in) CFRelease(_in);
    if (_out) CFRelease(_out);
    SEL unload=sel_registerName("unloadWithQoS:error:");
    if (_loaded && [_model respondsToSelector:unload])
        ((BOOL(*)(id,SEL,uint32_t,NSError**))objc_msgSend)(_model,unload,21U,nullptr);
}
@end
