// SPDX-License-Identifier: MIT
#include <DiskSystemAddOn.h>
#include <List.h>
#include <MutablePartition.h>

#include <new>


class Hammer2AddOn : public BDiskSystemAddOn {
public:
	Hammer2AddOn() : BDiskSystemAddOn("HAMMER2") {}

	virtual status_t CreatePartitionHandle(BMutablePartition* partition,
		BPartitionHandle** handle)
	{
		*handle = new(std::nothrow) BPartitionHandle(partition);
		return *handle ? B_OK : B_NO_MEMORY;
	}

	virtual bool CanInitialize(const BMutablePartition* partition)
	{
		return partition->Size() >= 32 * 1024 * 1024
			&& partition->Size() <= (256LL << 30);
	}

	virtual status_t ValidateInitialize(const BMutablePartition* partition,
		BString* name, const char*)
	{
		if (!CanInitialize(partition) || !name || name->IsEmpty()
			|| name->Length() >= B_FILE_NAME_LENGTH || name->FindFirst('/') >= 0)
			return B_BAD_VALUE;
		return B_OK;
	}

	virtual status_t Initialize(BMutablePartition* partition, const char* name,
		const char* parameters, BPartitionHandle** handle)
	{
		BString label(name);
		status_t result = ValidateInitialize(partition, &label, parameters);
		if (result == B_OK)
			result = partition->SetContentType(Name());
		if (result == B_OK)
			result = partition->SetContentName(name);
		if (result == B_OK)
			result = CreatePartitionHandle(partition, handle);
		if (result != B_OK)
			return result;
		partition->SetBlockSize(16384);
		partition->SetContentSize(partition->Size() & ~off_t(0x7fffff));
		partition->Changed(B_PARTITION_CHANGED_INITIALIZATION);
		return B_OK;
	}
};


status_t
get_disk_system_add_ons(BList* addOns)
{
	Hammer2AddOn* addOn = new(std::nothrow) Hammer2AddOn;
	if (!addOn || !addOns->AddItem(addOn)) {
		delete addOn;
		return B_NO_MEMORY;
	}
	return B_OK;
}
