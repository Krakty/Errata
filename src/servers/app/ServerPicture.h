/*
 * Copyright 2001-2019, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		DarkWyrm <bpmagic@columbus.rr.com>
 *		Stefano Ceccherini <stefano.ceccherini@gmail.com>
 *		Julian Harnath <julian.harnath@rwth-aachen.de>
 *		Stephan Aßmus <superstippi@gmx.de>
 */
#ifndef SERVER_PICTURE_H
#define SERVER_PICTURE_H


#include <DataIO.h>

#include <AutoDeleter.h>
#include <ObjectList.h>
#include <PictureDataWriter.h>
#include <Referenceable.h>


class BFile;
class Canvas;
class Layer;
class ServerApp;
class ServerFont;
class View;

namespace BPrivate {
	class LinkReceiver;
	class PortLink;
}
class BList;


class ServerPicture : public BReferenceable, public PictureDataWriter {
public:
		// How deep pictures can be nested in each other, and how many
		// nested pictures the playback of one picture draws in all. A
		// picture that draws its nested picture twice, nested in one that
		// does the same, and so on, would otherwise be played for ever.
		static const int32	kMaxNestingDepth = 64;
		static const int32	kMaxNestedPlays = 1 << 20;

		// The size from which on a picture takes no further drawing ops
		// when a client records into it, and above which uploaded picture
		// data is refused. Pictures of printed pages with photos take tens
		// of megabytes.
		static const int32	kMaxDataSize = 256 * 1024 * 1024;

public:
								ServerPicture();
								ServerPicture(const ServerPicture& other);
								ServerPicture(const char* fileName,
									int32 offset);
	virtual						~ServerPicture();

			int32				Token() { return fToken; }
			bool				SetOwner(ServerApp* owner);
			ServerApp*			Owner() const { return fOwner; }

			bool				ReleaseClientReference();

			bool				EnterStateChange();
			void				ExitStateChange();

			void				SyncState(Canvas* canvas);
			void				WriteFontState(const ServerFont& font,
									uint16 mask);

			void				Play(Canvas* target);

			void 				PushPicture(ServerPicture* picture);
			ServerPicture*		PopPicture();

			void				AppendPicture(ServerPicture* picture);
			int32				NestPicture(ServerPicture* picture);
			int32				NestingDepth() const
									{ return fNestingDepth; }

			int32				NestLayer(Layer* layer);
			Layer*				LayerAt(int32 index) const;

			off_t				DataLength() const;

			status_t			ImportData(BPrivate::LinkReceiver& link);
			status_t			ExportData(BPrivate::PortLink& link);

private:
	friend class PictureBoundingBoxPlayer;

			typedef BObjectList<ServerPicture> PictureList;
			typedef BObjectList<Layer> LayerList;

			int32				fToken;
			ObjectDeleter<BFile>
								fFile;
			ObjectDeleter<BPositionIO>
								fData;
			ObjectDeleter<PictureList>
								fPictures;
			ObjectDeleter<LayerList>
								fLayers;
			BReference<ServerPicture>
								fPushed;
			ServerApp*			fOwner;
			int32				fNestingDepth;
									// levels of pictures nested in this one
};


#endif	// SERVER_PICTURE_H
