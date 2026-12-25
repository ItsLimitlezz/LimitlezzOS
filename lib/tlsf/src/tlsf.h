#ifndef INCLUDED_tlsf
#define INCLUDED_tlsf

/*
** Two Level Segregated Fit memory allocator, version 3.2.
** Written by Matt Conte
**	https://github.com/mattconte/tlsf
**
** Based on the original documentation by Miguel Masmano:
**	http://www.gii.upv.es/tlsf/main/docs
**
** This implementation was written to the specification
** of the document, therefore no GPL restrictions apply.
** 
** Copyright (c) 2006-2016, Matt Conte
** All rights reserved.
** 
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions are met:
**     * Redistributions of source code must retain the above copyright
**       notice, this list of conditions and the following disclaimer.
**     * Redistributions in binary form must reproduce the above copyright
**       notice, this list of conditions and the following disclaimer in the
**       documentation and/or other materials provided with the distribution.
**     * Neither the name of the copyright holder nor the
**       names of its contributors may be used to endorse or promote products
**       derived from this software without specific prior written permission.
** 
** THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
** ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
** WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
** DISCLAIMED. IN NO EVENT SHALL MATT CONTE BE LIABLE FOR ANY
** DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
** (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
** LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
** ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
** SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <stddef.h>

/* LimitlezzOS: ESP-IDF links its own changed TLSF under the same names */
#define tlsf_add_pool lzapp_tlsf_add_pool
#define tlsf_align_size lzapp_tlsf_align_size
#define tlsf_alloc_overhead lzapp_tlsf_alloc_overhead
#define tlsf_block_size lzapp_tlsf_block_size
#define tlsf_block_size_max lzapp_tlsf_block_size_max
#define tlsf_block_size_min lzapp_tlsf_block_size_min
#define tlsf_check lzapp_tlsf_check
#define tlsf_check_pool lzapp_tlsf_check_pool
#define tlsf_create lzapp_tlsf_create
#define tlsf_create_with_pool lzapp_tlsf_create_with_pool
#define tlsf_destroy lzapp_tlsf_destroy
#define tlsf_free lzapp_tlsf_free
#define tlsf_get_pool lzapp_tlsf_get_pool
#define tlsf_malloc lzapp_tlsf_malloc
#define tlsf_memalign lzapp_tlsf_memalign
#define tlsf_pool_overhead lzapp_tlsf_pool_overhead
#define tlsf_realloc lzapp_tlsf_realloc
#define tlsf_remove_pool lzapp_tlsf_remove_pool
#define tlsf_size lzapp_tlsf_size
#define tlsf_used_size lzapp_tlsf_used_size
#define tlsf_walk_pool lzapp_tlsf_walk_pool


#if defined(__cplusplus)
extern "C" {
#endif

/* tlsf_t: a TLSF structure. Can contain 1 to N pools. */
/* pool_t: a block of memory that TLSF can manage. */
typedef void* tlsf_t;
typedef void* pool_t;

/* Create a TLSF structure, optionally with a pool using given bytes. */
/* mem must be at least tlsf_size() bytes. */
tlsf_t tlsf_create(void* mem);
tlsf_t tlsf_create_with_pool(void* mem, size_t bytes);
void tlsf_destroy(tlsf_t tlsf);

/* Get first pool from TLSF structure. */
pool_t tlsf_get_pool(tlsf_t tlsf);

/* Add/remove memory pools. */
pool_t tlsf_add_pool(tlsf_t tlsf, void* mem, size_t bytes);
void tlsf_remove_pool(tlsf_t tlsf, pool_t pool);

/* malloc/memalign/realloc/free replacements. */
void* tlsf_malloc(tlsf_t tlsf, size_t bytes);
void* tlsf_memalign(tlsf_t tlsf, size_t align, size_t bytes);
void* tlsf_realloc(tlsf_t tlsf, void* ptr, size_t size);
void tlsf_free(tlsf_t tlsf, void* ptr);

/* Returns internal block size, not original request size */
size_t tlsf_block_size(void* ptr);

/* Overheads/limits of internal structures. */
size_t tlsf_size(void);
size_t tlsf_align_size(void);
size_t tlsf_block_size_min(void);
size_t tlsf_block_size_max(void);
size_t tlsf_pool_overhead(void);
size_t tlsf_alloc_overhead(void);

/*
** Define TLSF_USED_SIZE_SUPPORT as 1, for tlsf.c and its callers alike, to
** count the bytes allocated: tlsf_used_size, and tlsf_destroy reports
** what's still allocated. Off by default: it costs every malloc and free.
*/
#ifndef TLSF_USED_SIZE_SUPPORT
#define TLSF_USED_SIZE_SUPPORT 0
#endif

#if TLSF_USED_SIZE_SUPPORT
/* Return current used size. */
size_t tlsf_used_size(tlsf_t tlsf);
#endif

/* Walk a pool using a given callback, for debugging. */
typedef void (*tlsf_walker)(void* ptr, size_t size, int used, void* user);
void tlsf_walk_pool(pool_t pool, tlsf_walker walker, void* user);
/* Returns nonzero if any internal consistency check fails. */
int tlsf_check(tlsf_t tlsf);
int tlsf_check_pool(pool_t pool);

#if defined(__cplusplus)
};
#endif

#endif
