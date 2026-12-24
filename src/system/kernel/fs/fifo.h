/*
 * Copyright 2008, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef _VFS_FIFO_H
#define _VFS_FIFO_H

#include <sys/uio.h>

#include <fs_interface.h>


status_t	create_fifo_vnode(fs_volume* superVolume, fs_vnode* vnode);
ssize_t		fifo_vector_io(fs_vnode* vnode, void* cookie,
				const iovec* vecs, size_t count, bool write);
void		fifo_init();


#endif	// _VFS_FIFO_H
