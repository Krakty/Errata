/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _AIO_H
#define _AIO_H


#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>


/* aio_cancel() return values */
#define AIO_CANCELED		1	/* all requested operations were canceled */
#define AIO_NOTCANCELED		2	/* at least one operation was in progress */
#define AIO_ALLDONE			3	/* all operations had already completed */

/* lio_listio() modes */
#define LIO_NOWAIT			0
#define LIO_WAIT			1

/* aiocb::aio_lio_opcode */
#define LIO_NOP				0
#define LIO_WRITE			1
#define LIO_READ			2


struct aiocb {
	int					aio_fildes;		/* file descriptor */
	off_t				aio_offset;		/* file offset */
	volatile void*		aio_buf;		/* location of buffer */
	size_t				aio_nbytes;		/* length of transfer */
	int					aio_reqprio;	/* request priority offset */
	struct sigevent		aio_sigevent;	/* notification */
	int					aio_lio_opcode;	/* operation for lio_listio() */

	/* private, owned by the implementation */
	ssize_t				__return_value;
	int					__error_code;
	int					__state;
	void*				__reserved[4];
};


#ifdef __cplusplus
extern "C" {
#endif

extern int		aio_cancel(int fildes, struct aiocb* aiocbp);
extern int		aio_error(const struct aiocb* aiocbp);
extern int		aio_fsync(int operation, struct aiocb* aiocbp);
extern int		aio_read(struct aiocb* aiocbp);
extern ssize_t	aio_return(struct aiocb* aiocbp);
extern int		aio_suspend(const struct aiocb* const list[], int nent,
					const struct timespec* timeout);
extern int		aio_write(struct aiocb* aiocbp);
extern int		lio_listio(int mode, struct aiocb* const list[], int nent,
					struct sigevent* sig);

#ifdef __cplusplus
}
#endif


#endif	/* _AIO_H */
