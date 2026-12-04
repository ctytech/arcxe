/*
 * What a VideoToolbox video decoder looks like to VideoToolbox, as far as this plug-in needs it.
 *
 * macOS's SDK has no header for this: VideoToolbox's decoders are plug-ins that only Apple writes. What is
 * declared here was read off the running system (macOS 26, x86_64) and is all there is to go by:
 *
 *   - the symbols are exported by CoreMedia and VideoToolbox (their .tbd files list them);
 *   - the layout of the tables was read from one of Apple's own decoders: tools/arcxe-vt.m --tables asks
 *     AppleH264SW for an instance and prints what CMBaseObjectGetVTable returns. The tables are packed to
 *     4 bytes: the first function pointer follows the 32-bit version at offset 4, not 8;
 *   - what the functions are given and must do was settled by trying: docs/HOW-IT-WORKS.md, "VideoToolbox".
 *
 * A decoder is a CoreMedia object (CMBaseObject) of the class VTVideoDecoderGetClassID() names, made by
 * CMDerivedObjectCreate with a table of two parts: what every CoreMedia object answers (CMBaseClass) and
 * what a video decoder answers (VTVideoDecoderClass). The object carries derivedStorageSize bytes of the
 * decoder's own, zeroed, which CMBaseObjectGetDerivedStorage returns.
 */
#ifndef ARCXE_VT_DECODER_ABI_H
#define ARCXE_VT_DECODER_ABI_H

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef uintptr_t CMBaseClassID;

typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;

#pragma pack(push, 4)

typedef struct {
    uint32_t version;                   /* 1 */
    size_t derivedStorageSize;
    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
    OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef key, CFAllocatorRef, void *valueOut);
    OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef key, CFTypeRef value);
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const void *protocolTable;
} CMBaseClass;

typedef struct {
    const void *reserved;
    const CMBaseClass *baseClass;
} CMBaseVTable;

/*
 * Version 1 is the seven functions below and three unused slots. Apple's own decoders say 3 and fill later
 * slots (tiles, multi-image); a table that says 1 is not asked for them. The zeros after finishDelayedFrames
 * are there so that a reader of a later version finds nothing rather than what follows this table.
 */
typedef struct {
    uint32_t version;                   /* 1 */
    OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags,
                            VTDecodeInfoFlags *infoFlagsOut);
    OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
    OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
    OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
    Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef, CMFormatDescriptionRef);
    OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
    void *unused[12];
} VTVideoDecoderClass;

typedef struct {
    CMBaseVTable base;
    const VTVideoDecoderClass *videoDecoderClass;
} VTVideoDecoderVTable;

#pragma pack(pop)

/* CoreMedia */
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const CMBaseVTable *, CMBaseClassID, CMBaseObjectRef *out);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern const CMBaseVTable *CMBaseObjectGetVTable(CMBaseObjectRef);

/* VideoToolbox: the decoder's side */
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession, CFDictionaryRef attributes);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus status,
                                                 VTDecodeInfoFlags infoFlags, CVImageBufferRef imageBuffer);

/*
 * VideoToolbox: making a decoder known to the process that calls this (no file is read). The factory is what
 * one of Apple's plug-ins names as CMFactoryFunction in its Info.plist; info takes the words of that entry's
 * CMMatchingInfo (VTIsHardwareAccelerated, VTRating) and CMClassImplementationID, and may be NULL: then the
 * decoder is rated below Apple's software ones and is not chosen where they exist.
 */
typedef OSStatus (*VTVideoDecoderFactory)(FourCharCode codecType, CFAllocatorRef, VTVideoDecoderRef *out);
extern OSStatus VTRegisterVideoDecoder(FourCharCode codecType, VTVideoDecoderFactory);
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codecType, CFDictionaryRef info, VTVideoDecoderFactory);

#endif
