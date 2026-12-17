/*
 * Copyright 2006, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stephan Aßmus <superstippi@gmx.de>
 */

#include "FreezeTransformationCommand.h"

#include <new>
#include <stdio.h>
#include <string.h>

#include <Catalog.h>
#include <Locale.h>
#include <StringFormat.h>

#include "GradientTransformable.h"
#include "PathSourceShape.h"
#include "Style.h"
#include "VectorPath.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Icon-O-Matic-FreezeTransformationCmd"


using std::nothrow;

// constructor
FreezeTransformationCommand::FreezeTransformationCommand(
								   PathSourceShape** const shapes,
								   int32 count)
	: Command(),
	  fShapes(shapes && count > 0 ? new (nothrow) PathSourceShape*[count] : NULL),
	  fOriginalTransformations(count > 0 ? new (nothrow) double[
									count * Transformable::matrix_size]
							   : NULL),
	  fCount(count)
{
	if (!fShapes || !fOriginalTransformations)
		return;

	memcpy(fShapes, shapes, sizeof(PathSourceShape*) * fCount);

	bool initOk = false;

	for (int32 i = 0; i < fCount; i++) {
		if (!fShapes[i])
			continue;
		if (!_CanFreeze(fShapes[i])) {
			// Leave this shape alone: resetting its transformation
			// without transferring it onto its paths would move it.
			fShapes[i] = NULL;
			continue;
		}
		if (!fShapes[i]->IsIdentity())
			initOk = true;
		fShapes[i]->StoreTo(&fOriginalTransformations[
			i * Transformable::matrix_size]);
	}

	if (!initOk) {
		delete[] fShapes;
		fShapes = NULL;
		delete[] fOriginalTransformations;
		fOriginalTransformations = NULL;
	}
}

// destructor
FreezeTransformationCommand::~FreezeTransformationCommand()
{
	delete[] fShapes;
	delete[] fOriginalTransformations;
}

// InitCheck
status_t
FreezeTransformationCommand::InitCheck()
{
	return fShapes && fOriginalTransformations ? B_OK : B_NO_INIT;
}

// Perform
status_t
FreezeTransformationCommand::Perform()
{
	for (int32 i = 0; i < fCount; i++) {
		if (!fShapes[i] || fShapes[i]->IsIdentity())
			continue;

		_ApplyTransformation(fShapes[i], *(fShapes[i]));
		fShapes[i]->Reset();
	}

	return B_OK;
}

// Undo
status_t
FreezeTransformationCommand::Undo()
{
	for (int32 i = 0; i < fCount; i++) {
		if (!fShapes[i])
			continue;

		// restore original transformation
		fShapes[i]->LoadFrom(&fOriginalTransformations[
			i * Transformable::matrix_size]);

		Transformable transform(*(fShapes[i]));
		if (!transform.IsValid() || transform.IsIdentity())
			continue;

		transform.Invert();
		_ApplyTransformation(fShapes[i], transform);
	}

	return B_OK;
}

// GetName
void
FreezeTransformationCommand::GetName(BString& name)
{
	static BStringFormat format(B_TRANSLATE("Freeze {0, plural, "
		"one{shape} other{shapes}}"));
	format.Format(name, fCount);
}

// #pragma mark -

// _CanFreeze
bool
FreezeTransformationCommand::_CanFreeze(PathSourceShape* shape)
{
	// The transformation can only be moved onto paths that no other shape
	// uses, since those shapes would move as well.
	int32 pathCount = shape->Paths()->CountItems();
	for (int32 i = 0; i < pathCount; i++) {
		VectorPath* path = shape->Paths()->ItemAtFast(i);
		int32 shapes = 0;
		int32 listeners = path->CountListeners();
		for (int32 j = 0; j < listeners; j++) {
			if (dynamic_cast<Shape*>(path->ListenerAtFast(j)))
				shapes++;
		}
		if (shapes > 1) {
			printf("Not freezing transformation of \"%s\", because path "
				"\"%s\" is shared with %" B_PRId32 " other shapes.\n",
				shape->Name(), path->Name(), shapes - 1);
			return false;
		}
	}
	return true;
}

// _ApplyTransformation
void
FreezeTransformationCommand::_ApplyTransformation(PathSourceShape* shape,
									const Transformable& transform)
{
	// apply the transformation to every assigned path (none of them
	// is shared with another shape, see _CanFreeze())
	int32 pathCount = shape->Paths()->CountItems();
	for (int32 i = 0; i < pathCount; i++)
		shape->Paths()->ItemAtFast(i)->ApplyTransform(transform);

	// take care of style too
	if (shape->Style() && shape->Style()->Gradient()) {
		// TODO: not if more than one shape have this style assigned!
		shape->Style()->Gradient()->Multiply(transform);
	}
}
