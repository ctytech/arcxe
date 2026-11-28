// SPDX-License-Identifier: MIT
//
// Apple's kernel class AppleGraphicsDeviceControl, as far as a kext that subclasses it has to know it, and the
// handful of IOSurface's kernel functions the display pipe calls. Apple ships no header for either.
//
// This file is NOT Apple's code and is not derived from a header of Apple's. It is written in this project's own
// words from what was read of the binaries of macOS 26.6.1 (25G76, x86_64) on an Arc A750 machine: the kext
// com.apple.AppleGraphicsDeviceControl 8.1.12 (its metaclass, its vtable, its exported symbols, its methods'
// instructions) and com.apple.iokit.IOSurface 393.5.8 (its exported symbols and how Apple's own drivers call
// them). docs/HOW-IT-WORKS.md, section 9 ("The middle route, read to its end"), says what was read and how.
//
// What a reading of a binary can get wrong is the reason for arcxe_agdc_class_check() at the end: before the kext
// makes an object of its subclass it compares what this file assumes with the class the running kernel has, and
// a kernel whose class is not this one gets no object, instead of a call into the wrong slot.
//
// The class, as read:
//   - a direct subclass of IOService; an object is 0x110 bytes (IOService's 0x88, then 0x88 of its own, which
//     this file does not name and nothing here touches); abstract;
//   - 276 virtual slots: IOService's 266, then ten of its own:
//       266  the vendor's attribute method, pure: every question the class's callers have of a GPU's control
//            object ends here. An attribute number; bytes in and how many; bytes out and where their size is;
//            the calling user client's argument block, or nothing for a caller in the kernel
//       267  the same with the class's own record of the calling client instead; the base version calls 266
//       268 to 275  reserved
//   - of IOService's methods it replaces start, stop, terminate, message and newUserClient (and the two every
//     class replaces);
//   - three plain (not virtual) methods take a kernel caller's question to slot 267 through the class's filter:
//     getDeviceAttribute, setDeviceAttribute, doDeviceAttribute.
//
// The declaration below has exactly those virtual methods in that order, so that the compiler lays a subclass's
// table out as the kernel's is. The macro declares the usual things of an abstract IOKit class (its metaclass,
// its constructor taking one, its destructor); they are Apple's symbols and the kext links them.

#ifndef ARCXE_AGDC_CLASS_H
#define ARCXE_AGDC_CLASS_H

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>

struct AGDCClientState_t;       // the class's record of a user client that asks; only ever passed on

class AppleGraphicsDeviceControl : public IOService {
    OSDeclareAbstractStructors(AppleGraphicsDeviceControl)

    uint8_t fClassOwn[0x110 - sizeof(IOService)];       // the class's own members: not this file's to know

public:
    // what the class replaces of IOService's
    virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual bool terminate(IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
    virtual IOReturn message(UInt32 type, IOService *provider, void *argument = NULL) APPLE_KEXT_OVERRIDE;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler) APPLE_KEXT_OVERRIDE;

    // slot 266
    virtual IOReturn vendor_doDeviceAttribute(unsigned int attribute, unsigned long *in, unsigned long inSize,
                                              unsigned long *out, unsigned long *outSize,
                                              IOExternalMethodArguments *arguments) = 0;
    // slot 267
    virtual IOReturn vendor_doDeviceAttribute(unsigned int attribute, unsigned long *in, unsigned long inSize,
                                              unsigned long *out, unsigned long *outSize, AGDCClientState_t *client);
    // slots 268 to 275
    virtual void _RESERVEDAppleGraphicsDeviceControl0();
    virtual void _RESERVEDAppleGraphicsDeviceControl1();
    virtual void _RESERVEDAppleGraphicsDeviceControl2();
    virtual void _RESERVEDAppleGraphicsDeviceControl3();
    virtual void _RESERVEDAppleGraphicsDeviceControl4();
    virtual void _RESERVEDAppleGraphicsDeviceControl5();
    virtual void _RESERVEDAppleGraphicsDeviceControl6();
    virtual void _RESERVEDAppleGraphicsDeviceControl7();

    // a kernel caller's way in (not virtual): out and *outSize for an answer, in and inSize for what is sent
    IOReturn getDeviceAttribute(unsigned int attribute, unsigned long *out, unsigned long *outSize);
    IOReturn setDeviceAttribute(unsigned int attribute, unsigned long *in, unsigned long inSize);
    IOReturn doDeviceAttribute(unsigned int attribute, unsigned long *in, unsigned long inSize, unsigned long *out,
                               unsigned long *outSize);
};

static_assert(sizeof(IOService) == 0x88, "IOService is 0x88 bytes in the kernel this was read from");
static_assert(sizeof(AppleGraphicsDeviceControl) == 0x110, "AppleGraphicsDeviceControl is 0x110 bytes there");

#define ARCXE_AGDC_SLOT_START           184
#define ARCXE_AGDC_SLOT_STOP            185
#define ARCXE_AGDC_SLOT_TERMINATE       192
#define ARCXE_AGDC_SLOT_MESSAGE         230
#define ARCXE_AGDC_SLOT_NEW_USER_CLIENT 238
#define ARCXE_AGDC_SLOT_VENDOR          266
#define ARCXE_AGDC_SLOT_VENDOR_CLIENT   267
#define ARCXE_AGDC_SLOT_RESERVED0       268
#define ARCXE_AGDC_SLOTS                276

// The class's table of virtual methods and the functions that must be in it, by their names in Apple's kext, as
// data to compare addresses with (they are never called through these declarations).
extern "C" {
extern void *const arcxe_agdc_vtable[] __asm__("__ZTV26AppleGraphicsDeviceControl");
void arcxe_agdc_fn_start(void) __asm__("__ZN26AppleGraphicsDeviceControl5startEP9IOService");
void arcxe_agdc_fn_stop(void) __asm__("__ZN26AppleGraphicsDeviceControl4stopEP9IOService");
void arcxe_agdc_fn_terminate(void) __asm__("__ZN26AppleGraphicsDeviceControl9terminateEj");
void arcxe_agdc_fn_message(void) __asm__("__ZN26AppleGraphicsDeviceControl7messageEjP9IOServicePv");
void arcxe_agdc_fn_new_user_client(void)
    __asm__("__ZN26AppleGraphicsDeviceControl13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient");
void arcxe_agdc_fn_vendor_client(void)
    __asm__("__ZN26AppleGraphicsDeviceControl24vendor_doDeviceAttributeEjPmmS0_S0_P17AGDCClientState_t");
void arcxe_agdc_fn_reserved0(void) __asm__("__ZN26AppleGraphicsDeviceControl36_RESERVEDAppleGraphicsDeviceControl0Ev");
void arcxe_agdc_fn_reserved7(void) __asm__("__ZN26AppleGraphicsDeviceControl36_RESERVEDAppleGraphicsDeviceControl7Ev");
void __cxa_pure_virtual(void);
}

// Is the running kernel's class the one this file describes? NULL, or what is not as assumed.
//   - its size, and that it sits directly on IOService, whose size is the SDK's;
//   - its table: the two words in front of the first slot are the compiler's (an offset of 0 and no type
//     information), then at the slots this file gives numbers to, the functions it gives names to; slot 266 is
//     the pure-virtual stub; the slot after the last is not the class's any more (the table ends there).
// Nothing is called, only addresses are compared.
static inline const char *arcxe_agdc_class_check(void)
{
    const OSMetaClass *cls = AppleGraphicsDeviceControl::metaClass;
    void *const *slot = &arcxe_agdc_vtable[2];

    if (!cls || !IOService::metaClass)
        return "no such class";
    if (cls->getClassSize() != sizeof(AppleGraphicsDeviceControl))
        return "an object of the class has another size";
    if (cls->getSuperClass() != IOService::metaClass)
        return "the class does not sit directly on IOService";
    if (IOService::metaClass->getClassSize() != sizeof(IOService))
        return "IOService has another size than in the SDK";
    if (strcmp(cls->getClassName(), "AppleGraphicsDeviceControl"))
        return "the class has another name";
    if (arcxe_agdc_vtable[0] != NULL)
        return "the table of virtual methods does not begin as one";
    if (slot[ARCXE_AGDC_SLOT_START] != (void *)&arcxe_agdc_fn_start || slot[ARCXE_AGDC_SLOT_STOP] != (void *)&arcxe_agdc_fn_stop)
        return "start or stop is not where IOService has them";
    if (slot[ARCXE_AGDC_SLOT_TERMINATE] != (void *)&arcxe_agdc_fn_terminate)
        return "terminate is not where IOService has it";
    if (slot[ARCXE_AGDC_SLOT_MESSAGE] != (void *)&arcxe_agdc_fn_message)
        return "message is not where IOService has it";
    if (slot[ARCXE_AGDC_SLOT_NEW_USER_CLIENT] != (void *)&arcxe_agdc_fn_new_user_client)
        return "newUserClient is not where IOService has it";
    if (slot[ARCXE_AGDC_SLOT_VENDOR] != (void *)&__cxa_pure_virtual)
        return "slot 266 is not the pure attribute method";
    if (slot[ARCXE_AGDC_SLOT_VENDOR_CLIENT] != (void *)&arcxe_agdc_fn_vendor_client)
        return "slot 267 is not the attribute method for a client";
    if (slot[ARCXE_AGDC_SLOT_RESERVED0] != (void *)&arcxe_agdc_fn_reserved0 ||
        slot[ARCXE_AGDC_SLOTS - 1] != (void *)&arcxe_agdc_fn_reserved7)
        return "the reserved slots are not where they were";
    return NULL;
}

// --- IOSurface ---------------------------------------------------------------------------------------------------
//
// IOSurface's kernel functions the pipe calls, each declared as a plain function with the object as its first
// argument and bound to the method's name in Apple's kext (on x86_64 that is how a method is called). All are
// exported and none is virtual, so nothing here depends on a table's layout. As read:
//   root()                     the one IOSurfaceRoot, or NULL
//   lookupSurface(id, task)    the surface of that ID if the task may see it, with a reference for the caller that
//                              one release() gives back (the surface is an OSObject); else NULL
//   the getters                plain values. The "plane" ones answer for plane 0 of a surface without planes too
//   getMemoryDescriptor()      the surface's memory, not retained (it lives as long as the surface is held), may
//                              be NULL. Pageable: to be prepared before it is read and completed after
//   getProtectionOptions()     not 0: protected content, which is not to be copied

class IOSurface;
class IOSurfaceRoot;

extern "C" {
IOSurfaceRoot *arcxe_iosurface_root(void) __asm__("__ZN13IOSurfaceRoot4rootEv");
IOSurface *arcxe_iosurface_lookup(IOSurfaceRoot *root, uint32_t id, task_t task) __asm__("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
uint32_t arcxe_iosurface_format(const IOSurface *s) __asm__("__ZNK9IOSurface14getPixelFormatEv");
uint32_t arcxe_iosurface_plane_count(const IOSurface *s) __asm__("__ZNK9IOSurface13getPlaneCountEv");
uint64_t arcxe_iosurface_plane_width(const IOSurface *s, uint32_t plane) __asm__("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t arcxe_iosurface_plane_height(const IOSurface *s, uint32_t plane) __asm__("__ZNK9IOSurface14getPlaneHeightEj");
uint64_t arcxe_iosurface_plane_bytes_per_row(const IOSurface *s, uint32_t plane) __asm__("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t arcxe_iosurface_plane_offset(const IOSurface *s, uint32_t plane) __asm__("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t arcxe_iosurface_aligned_offset(const IOSurface *s) __asm__("__ZNK9IOSurface22getClientAlignedOffsetEv");
uint64_t arcxe_iosurface_protection(const IOSurface *s) __asm__("__ZNK9IOSurface20getProtectionOptionsEv");
IOMemoryDescriptor *arcxe_iosurface_memory(const IOSurface *s) __asm__("__ZNK9IOSurface19getMemoryDescriptorEv");
}

#endif
