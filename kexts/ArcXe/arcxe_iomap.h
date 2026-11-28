/* SPDX-License-Identifier: MIT */
/*
 * The options ArcXe gives IOKit for a view of a buffer in a process (IOMemoryDescriptor::createMappingInTask), as
 * plain C: os-xnu.cpp passes them on, and the host model (tests/host/mock_os.c) is asked for a view with the same
 * options and does with them what IOKit does. The values are IOKit's (IOMapTypes.h); os-xnu.cpp checks that at
 * compile time.
 *
 * Why this is a file of its own: ArcXe 0.8.0 asked without kIOMapUnique. IOKit then hands a task that already has
 * a mapping of the same memory that mapping again, the same object at the same address, and IOMemoryMap::unmap()
 * on it takes it away for everyone who holds it. A process that mapped a buffer twice and gave one view back lost
 * the other (seen on an A750: the next access through it faulted). Every view is a mapping of its own now.
 */
#ifndef ARCXE_IOMAP_H
#define ARCXE_IOMAP_H

#define ARCXE_IOMAP_ANYWHERE        0x00000001u     /* kIOMapAnywhere: IOKit chooses the address */
#define ARCXE_IOMAP_CACHE_MASK      0x00000f00u     /* kIOMapCacheMask */
#define ARCXE_IOMAP_DEFAULT_CACHE   0x00000000u     /* kIOMapDefaultCache */
#define ARCXE_IOMAP_WRITE_COMBINE   0x00000400u     /* kIOMapWriteCombineCache */
#define ARCXE_IOMAP_UNIQUE          0x04000000u     /* kIOMapUnique: a mapping of its own, never one that exists */

static inline unsigned int arcxe_user_map_options(int write_combine)
{
    return ARCXE_IOMAP_ANYWHERE | ARCXE_IOMAP_UNIQUE |
           (write_combine ? ARCXE_IOMAP_WRITE_COMBINE : ARCXE_IOMAP_DEFAULT_CACHE);
}

#endif
