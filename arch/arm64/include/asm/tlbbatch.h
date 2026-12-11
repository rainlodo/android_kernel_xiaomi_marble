/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_TLBBATCH_H
#define __ASM_TLBBATCH_H

/* Broadcast TLB invalidation does not require a CPU mask. */
struct arch_tlbflush_unmap_batch {
};

#endif
