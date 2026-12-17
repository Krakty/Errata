// SPDX-License-Identifier: MIT
#include <boot/partitions.h>
#include <boot/vfs.h>
#include <sys/stat.h>

#include "Volume.h"


namespace {

using Hammer2::Key;
using Hammer2::Ref;
using Hammer2::Volume;


struct BootVolumeReader : Volume {
	explicit BootVolumeReader(boot::Partition* partition)
		: Volume(open_node(partition, O_RDONLY), partition->Size()), references(1) {}

	~BootVolumeReader()
	{
		if (fd >= 0)
			close(fd);
	}

	void Release()
	{
		if (--references == 0)
			delete this;
	}

	unsigned references;
};


template<class Base>
class BootNode : public Base {
public:
	BootNode(BootVolumeReader& volume, Hammer2::Node& node)
		: fVolume(volume), fNode(node)
	{
		fVolume.references++;
	}

	virtual ~BootNode() { fVolume.Release(); }
	virtual ino_t Inode() const { return fNode.inode.meta.inum; }

	virtual status_t GetName(char* buffer, size_t size) const
	{
		size_t length = fNode.inode.meta.name_len;
		if (size <= length)
			return B_BUFFER_OVERFLOW;
		memcpy(buffer, fNode.inode.filename, length);
		buffer[length] = 0;
		return B_OK;
	}

protected:
	BootVolumeReader& fVolume;
	Hammer2::Node& fNode;
};


class File : public BootNode<Node> {
public:
	File(BootVolumeReader& volume, Hammer2::Node& file)
		: BootNode<Node>(volume, file) {}

	virtual off_t Size() const { return fNode.inode.meta.size; }

	virtual int32 Type() const
	{
		return fNode.inode.meta.type == HAMMER2_OBJTYPE_SOFTLINK ? S_IFLNK : S_IFREG;
	}

	virtual ssize_t ReadAt(void*, off_t pos, void* buffer, size_t size)
	{
		if (pos < 0)
			return B_BAD_VALUE;
		status_t status = fVolume.Read(fNode, pos, buffer, size);
		return status == B_OK ? (ssize_t)size : status;
	}

	virtual ssize_t WriteAt(void*, off_t, const void*, size_t)
	{
		return B_READ_ONLY_DEVICE;
	}

	virtual status_t ReadLink(char* buffer, size_t size)
	{
		if (Type() != S_IFLNK || (uint64)Size() >= size)
			return B_BAD_VALUE;
		ssize_t bytes = ReadAt(NULL, 0, buffer, size);
		if (bytes < 0)
			return bytes;
		buffer[bytes] = 0;
		return B_OK;
	}
};


class Folder : public BootNode<Directory> {
public:
	Folder(BootVolumeReader& volume, Hammer2::Node& directory)
		: BootNode<Directory>(volume, directory) {}

	virtual status_t Open(void** cookie, int mode)
	{
		*cookie = new(std::nothrow) size_t(0);
		return *cookie ? Directory::Open(cookie, mode) : B_NO_MEMORY;
	}

	virtual status_t Close(void* cookie)
	{
		delete (size_t*)cookie;
		return Directory::Close(NULL);
	}

	virtual Node* LookupDontTraverse(const char* name)
	{
		if (!strcmp(name, ".") || (!strcmp(name, "..") && Inode() == 1)) {
			Acquire();
			return this;
		}
		Key id;
		if (!strcmp(name, ".."))
			id = fNode.inode.meta.iparent;
		else {
			size_t i;
			if (fVolume.Lookup(fNode, name, i) != B_OK)
				return NULL;
			id = fNode.refs.items[i].embed.dirent.inum;
		}
		Hammer2::Node* node;
		if (fVolume.GetNode(id, node) != B_OK)
			return NULL;
		switch (node->inode.meta.type) {
			case HAMMER2_OBJTYPE_DIRECTORY:
				return new(std::nothrow) Folder(fVolume, *node);
			case HAMMER2_OBJTYPE_REGFILE:
			case HAMMER2_OBJTYPE_SOFTLINK:
				return new(std::nothrow) File(fVolume, *node);
		}
		return NULL;
	}

	virtual status_t GetNextEntry(void* cookie, char* buffer, size_t size)
	{
		size_t& i = *(size_t*)cookie;
		while (i < fNode.refs.count) {
			const Ref& ref = fNode.refs.items[i++];
			if (ref.type != HAMMER2_BREF_TYPE_DIRENT)
				continue;
			if (size <= ref.embed.dirent.namlen)
				return B_BUFFER_OVERFLOW;
			return fVolume.EntryName(ref, buffer);
		}
		return B_ENTRY_NOT_FOUND;
	}

	virtual status_t GetNextNode(void* cookie, Node** node)
	{
		char name[256];
		status_t status = GetNextEntry(cookie, name, sizeof(name));
		if (status != B_OK)
			return status;
		*node = LookupDontTraverse(name);
		return *node ? B_OK : B_BAD_DATA;
	}

	virtual status_t Rewind(void* cookie)
	{
		*(size_t*)cookie = 0;
		return B_OK;
	}

	virtual bool IsEmpty()
	{
		return fNode.refs.Find(HAMMER2_DIRHASH_VISIBLE) == fNode.refs.count;
	}
};


static float
Identify(boot::Partition* partition, off_t* checksumOffset)
{
	int fd = open_node(partition, O_RDONLY);
	if (fd < 0)
		return 0;
	Hammer2::Header* header = new(std::nothrow) Hammer2::Header;
	unsigned slot = 0;
	status_t status = header ? Hammer2::ReadHeader(fd, partition->Size(),
		*header, slot) : B_NO_MEMORY;
	delete header;
	close(fd);
	*checksumOffset = slot * HAMMER2_ZONE_BYTES64;
	return status == B_OK ? 0.9f : 0;
}


static status_t
GetFileSystem(boot::Partition* partition, Directory** root)
{
	BootVolumeReader* volume = new(std::nothrow) BootVolumeReader(partition);
	if (!volume)
		return B_NO_MEMORY;
	status_t status = volume->fd < 0 ? B_IO_ERROR : volume->Mount(NULL, true);
	if (status == B_OK) {
		*root = new(std::nothrow) Folder(*volume, volume->root);
		if (!*root)
			status = B_NO_MEMORY;
	}
	volume->Release();
	return status;
}

} // namespace


file_system_module_info gHammer2FileSystemModule = {
	"file_systems/hammer2/v1", "HAMMER2", Identify, GetFileSystem
};
