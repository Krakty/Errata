/*
 * Copyright 2011, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Distributed under the terms of the MIT License.
 */


#include "OldUnpackingNodeAttributes.h"

#include "PackageNode.h"


/*!	\a modifiedTime is the time the node reported before the change. It is
	not always the one of \a packageNode: a directory whose entries changed
	while the volume was mounted reports the later time of that change (see
	UnpackingDirectory::EntriesChanged()), and the indices have it under
	that time.
*/
OldUnpackingNodeAttributes::OldUnpackingNodeAttributes(
	PackageNode* packageNode, const timespec& modifiedTime)
	:
	fPackageNode(packageNode),
	fModifiedTime(modifiedTime)
{
}


timespec
OldUnpackingNodeAttributes::ModifiedTime() const
{
	return fModifiedTime;
}


off_t
OldUnpackingNodeAttributes::FileSize() const
{
	return fPackageNode != NULL ? fPackageNode->FileSize() : 0;
}


void*
OldUnpackingNodeAttributes::IndexCookieForAttribute(const StringKey& name) const
{
	return fPackageNode != NULL
		? fPackageNode->IndexCookieForAttribute(name) : NULL;
}
