// SPDX-License-Identifier: MIT

#include <errno.h>
#include <OS.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <virtgpu_render.h>


#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: %s: %s\n", \
	__LINE__, #test, strerror(errno)); exit(1); } } while (0)
#define IO(fd, op, arg) ioctl(fd, VIRTGPU_RENDER_##op, &arg, sizeof(arg))


static int
open_node()
{
	int fd = open("/dev/gpu/virtio_gpu/0", O_RDWR);
	virtgpu_render_version version = { 0, 2 };
	CHECK(fd >= 0 && IO(fd, GET_VERSION, version) == 0 && version.version == 2);
	return fd;
}


static uint32
texture(int fd, uint32** pixels)
{
	// Virgl 2D BGRA sampler.
	virtgpu_render_resource_create image = {};
	image.target = 2;
	image.format = 1;
	image.bind = 8;
	image.width = image.height = 32;
	image.depth = image.array_size = 1;
	image.size = 4096;
	image.stride = 128;
	CHECK(IO(fd, RESOURCE_CREATE, image) == 0);
	virtgpu_render_map map = {};
	map.handle = image.bo_handle;
	CHECK(IO(fd, MAP, map) == 0);
	*pixels = (uint32*)map.address;
	return map.handle;
}


static void
transfer(int fd, uint32 handle, bool upload)
{
	virtgpu_render_transfer request = {};
	request.bo_handle = handle;
	request.box.w = request.box.h = 32;
	request.box.d = 1;
	request.stride = 128;
	request.layer_stride = 4096;
	CHECK(ioctl(fd, upload ? VIRTGPU_RENDER_TRANSFER_TO_HOST
		: VIRTGPU_RENDER_TRANSFER_FROM_HOST, &request, sizeof(request)) == 0);
}


int
main()
{
	int producer = open_node();
	uint32* pixels;
	uint32 handle = texture(producer, &pixels);
	for (uint32 i = 0; i < 1024; i++)
		pixels[i] = 0xff102030 + i;
	transfer(producer, handle, true);

	virtgpu_render_syncobj_create sync = {};
	CHECK(IO(producer, SYNCOBJ_CREATE, sync) == 0);
	virtgpu_render_share grant = { handle, getpid(), sync.handle, 0 };
	CHECK(IO(producer, SHARE, grant) != 0 && errno == B_BUSY);
	CHECK(IO(producer, SHARE_ASYNC, grant) != 0 && errno == B_BUSY);
	virtgpu_render_present page = {};
	CHECK(IO(producer, PRESENT, page) != 0 && errno == B_NOT_ALLOWED);
	virtgpu_render_syncobj_array signal = { (addr_t)&sync.handle, 1, 0 };
	CHECK(IO(producer, SYNCOBJ_SIGNAL, signal) == 0);
	CHECK(IO(producer, SHARE, grant) == 0);
	grant.team = -1;
	CHECK(IO(producer, SHARE, grant) == 0);

	int pipes[2], ack[2];
	CHECK(pipe(pipes) == 0 && pipe(ack) == 0);
	pid_t parent = getpid();
	pid_t child = fork();
	CHECK(child >= 0);
	char byte = 0;
	if (child != 0) {
		grant.team = child;
		CHECK(IO(producer, SHARE, grant) == 0);
		int other = open_node();
		virtgpu_render_share denied = { handle, parent, 0, 0 };
		CHECK(IO(other, IMPORT, denied) != 0 && errno == B_NOT_ALLOWED);
		close(other);
		CHECK(write(pipes[1], &byte, 1) == 1);
		CHECK(read(ack[0], &byte, 1) == 1);
		CHECK(IO(producer, SHARE, grant) != 0 && errno == B_BUSY);
		virtgpu_render_close_handle drop = { handle, 0 };
		CHECK(IO(producer, CLOSE_HANDLE, drop) == 0);
		close(producer);
		CHECK(write(pipes[1], &byte, 1) == 1);
		int status;
		CHECK(waitpid(child, &status, 0) == child && status == 0);
		puts("cross-team GPU copy, acquire, isolation and producer close passed");
		return 0;
	}

	close(producer);
	int consumer = open_node();
	uint32 target = texture(consumer, &pixels);
	CHECK(read(pipes[0], &byte, 1) == 1);
	virtgpu_render_share import = { handle, parent, 0, 0 };
	CHECK(IO(consumer, IMPORT, import) == 0);
	CHECK(IO(consumer, IMPORT, import) != 0);
	virtgpu_render_map map = {};
	map.handle = handle;
	CHECK(IO(consumer, MAP, map) != 0 && errno == B_NOT_ALLOWED);
	CHECK(write(ack[1], &byte, 1) == 1);
	CHECK(read(pipes[0], &byte, 1) == 1);

	// VIRGL_CCMD_RESOURCE_COPY_REGION on the consumer context.
	uint32 copy[] = { 17 | (13 << 16), target, 0, 0, 0, 0,
		handle, 0, 0, 0, 0, 32, 32, 1 };
	uint32 handles[] = { handle, target };
	virtgpu_render_execbuffer exec = {};
	exec.command = (addr_t)copy;
	exec.size = sizeof(copy);
	exec.bo_handles = (addr_t)handles;
	exec.num_bo_handles = 2;
	exec.flags = VIRTGPU_EXECBUF_FENCE_FD_OUT;
	CHECK(IO(consumer, EXECBUFFER, exec) == 0);
	// Hand the copy to another context without waiting on the CPU. The
	// driver must either return a completed buffer or arm the wakeup.
	int reader = open_node();
	sem_id ready = create_sem(0, "GPU acquire");
	CHECK(ready >= 0);
	virtgpu_render_share current = { target, getpid(), (uint32)exec.fence_fd, 0 };
	CHECK(IO(consumer, SHARE_ASYNC, current) == 0);
	current.ready = ready;
	int result = IO(reader, IMPORT, current);
	if (result != 0) {
		CHECK(errno == B_WOULD_BLOCK);
		CHECK(acquire_sem_etc(ready, 1, B_RELATIVE_TIMEOUT, 1000000) == B_OK);
		CHECK(IO(reader, IMPORT, current) == 0);
		puts("asynchronous fence wakeup passed");
	}
	CHECK(IO(reader, IMPORT, current) != 0);
	CHECK(IO(consumer, SHARE_ASYNC, current) == 0);
	CHECK(IO(reader, IMPORT, current) == 0);
	CHECK(IO(reader, IMPORT, current) != 0);
	close(reader);
	delete_sem(ready);

	virtgpu_render_syncobj_wait wait = {};
	wait.handles = (addr_t)&exec.fence_fd;
	wait.count_handles = 1;
	wait.timeout_nsec = (system_time() + 1000000) * 1000;
	CHECK(IO(consumer, SYNCOBJ_WAIT, wait) == 0);
	transfer(consumer, target, false);
	for (uint32 i = 0; i < 1024; i++)
		CHECK(pixels[i] == 0xff102030 + i);
	close(consumer);
	return 0;
}
