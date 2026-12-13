// Experimental frame generation (120 Hz > Frame Generation): the frame halfway between two guest frames, made by
// VideoToolbox's low-latency frame interpolation (VTLowLatencyFrameInterpolation, macOS / iOS 26+; an ML model that
// finds the motion itself, so 2D and 3D games alike and no motion vectors or depth from the game). Used by
// host/upscale.mm only while a paced game (main.cpp gles_pace: an App Store GL app held to 60 Hz) is in front.
//
// The model takes 4:2:0 video-range YUV only: frames go BGRA -> 420v and the result 420v -> BGRA on the GPU here.
// Measured on an M4 Pro (640x960): ~3.3 ms per frame, 75 ms to load the model once.
#pragma once
#import <Metal/Metal.h>

@interface PUFrameGen : NSObject
/// nil when the OS has no VTLowLatencyFrameInterpolation, it is not supported here, or setup failed. The model loads
/// in the background: `ready` turns true when it can take frames.
+ (nullable instancetype)makeWithDevice:(nonnull id<MTLDevice>)dev width:(int)w height:(int)h slots:(int)slots;
@property(nonatomic, readonly) int width, height;
@property(nonatomic, readonly) BOOL ready;
/// Encodes the conversion of frame `tex` (BGRA8Unorm, w x h) into YUV slot `slot` (0..slots-1).
- (void)encodeIngest:(nonnull id<MTLCommandBuffer>)cb tex:(nonnull id<MTLTexture>)tex slot:(int)slot;
/// Once both slots are ingested (their command buffers completed): interpolates at phase 0.5 on a background queue,
/// converts the result to BGRA (shader read, PixelFormatView) and calls done on the main queue with it, or nil on
/// failure. The texture stays valid until the next-but-one call.
- (void)interpolatePrev:(int)prevSlot cur:(int)curSlot done:(nonnull void (^)(id<MTLTexture> _Nullable out))done;
@end
