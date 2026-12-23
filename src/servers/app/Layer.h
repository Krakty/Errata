/*
 * Copyright 2015 Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT license.
 */
#ifndef LAYER_H
#define LAYER_H


#include "ServerPicture.h"

#include "IntPoint.h"


class AlphaMask;
class Canvas;
class UtilityBitmap;


class Layer : public ServerPicture {
public:
	// How deep a client can nest layers in a view. Each level is another
	// bitmap, and another level of recursion when the layers are blended.
	static	const int32			kMaxDepth = 32;

public:
								Layer(uint8 opacity, int32 depth = 0);
	virtual						~Layer();

			void				PushLayer(Layer* layer);
			Layer*				PopLayer();

			int32				Depth() const
									{ return fDepth; }
			void				IgnoreNestedLayer()
									{ fIgnoredLayers++; }
			bool				EndIgnoredLayer();

			UtilityBitmap*		RenderToBitmap(Canvas* canvas);

			IntPoint			LeftTopOffset() const;
			uint8				Opacity() const;

private:
			BRect				_DetermineBoundingBox(Canvas* canvas);
			UtilityBitmap*		_AllocateBitmap(const BRect& bounds);

private:
			uint8				fOpacity;
			IntPoint			fLeftTopOffset;
			int32				fDepth;
									// layers around this one
			int32				fIgnoredLayers;
									// layers begun in this one beyond
									// kMaxDepth, drawn as part of it
};


#endif // LAYER_H
