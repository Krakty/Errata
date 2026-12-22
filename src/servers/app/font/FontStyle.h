/*
 * Copyright 2001-2008, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		DarkWyrm <bpmagic@columbus.rr.com>
 *		Axel Dörfler, axeld@pinc-software.de
 */
#ifndef FONT_STYLE_H_
#define FONT_STYLE_H_


#include <Font.h>
#include <Locker.h>
#include <Node.h>
#include <ObjectList.h>
#include <Path.h>
#include <Rect.h>
#include <Referenceable.h>
#include <String.h>

#include <ft2build.h>
#include FT_FREETYPE_H


struct node_ref;
class FontFamily;
class FontManager;
class ServerFont;


/*!	What the font manager needs to know of a style without opening its font
	file: what a scan of the font file found, as the font scan cache keeps it.
*/
struct font_style_info {
	FT_Long			faceIndex;
	BString			familyName;
	BString			styleName;
	bool			fixedWidth;
	bool			scalable;
	bool			hasKerning;
	bool			fullAndHalfFixed;
	int32			tunedCount;
	int32			glyphCount;
	int32			charMapCount;
	font_height		height;

	static	void	FromFace(FT_Face face, font_style_info& info);
};


/*!
	\class FontStyle FontStyle.h
	\brief Object used to represent a font style

	FontStyle objects help abstract a lot of the font engine details while
	still offering plenty of information the style in question.
*/
class FontStyle : public BReferenceable {
	public:
						FontStyle(node_ref& nodeRef, const char* path,
							FT_Face face, FontManager* fontManager);
						FontStyle(node_ref& nodeRef, const char* path,
							FT_Face face, const font_style_info& info,
							FontManager* fontManager);
							// face may be NULL: the font file is then only
							// opened when the face is first needed
		virtual			~FontStyle();

		const node_ref& NodeRef() const { return fNodeRef; }

		bool			Lock();
		void			Unlock();

/*!
	\fn bool FontStyle::IsFixedWidth(void)
	\brief Determines whether the font's character width is fixed
	\return true if fixed, false if not
*/
		bool			IsFixedWidth() const
							{ return fInfo.fixedWidth; }


/*	\fn bool FontStyle::IsFullAndHalfFixed()
	\brief Determines whether the font has 2 different, fixed, widths.
	\return false (for now)
*/
		bool			IsFullAndHalfFixed() const
							{ return fInfo.fullAndHalfFixed; };

/*!
	\fn bool FontStyle::IsScalable(void)
	\brief Determines whether the font can be scaled to any size
	\return true if scalable, false if not
*/
		bool			IsScalable() const
							{ return fInfo.scalable; }
/*!
	\fn bool FontStyle::HasKerning(void)
	\brief Determines whether the font has kerning information
	\return true if kerning info is available, false if not
*/
		bool			HasKerning() const
							{ return fInfo.hasKerning; }
/*!
	\fn bool FontStyle::HasTuned(void)
	\brief Determines whether the font contains strikes
	\return true if it has strikes included, false if not
*/
		bool			HasTuned() const
							{ return fInfo.tunedCount > 0; }
/*!
	\fn bool FontStyle::TunedCount(void)
	\brief Returns the number of strikes the style contains
	\return The number of strikes the style contains
*/
		int32			TunedCount() const
							{ return fInfo.tunedCount; }
/*!
	\fn bool FontStyle::GlyphCount(void)
	\brief Returns the number of glyphs in the style
	\return The number of glyphs the style contains
*/
		uint16			GlyphCount() const
							{ return fInfo.glyphCount; }
/*!
	\fn bool FontStyle::CharMapCount(void)
	\brief Returns the number of character maps the style contains
	\return The number of character maps the style contains
*/
		uint16			CharMapCount() const
							{ return fInfo.charMapCount; }

		const char*		Name() const
							{ return fName.String(); }
		FontFamily*		Family() const
							{ return fFamily; }
		uint16			ID() const
							{ return fID; }
		uint32			Flags() const;

		uint16			Face() const
							{ return fFace; }
		uint16			PreservedFace(uint16) const;

		const char*		Path() const;
		void			UpdatePath(const node_ref& parentNodeRef);

		void			GetHeight(float size, font_height &height) const;
		font_direction	Direction() const
							{ return B_FONT_LEFT_TO_RIGHT; }
		font_file_format FileFormat() const
							{ return B_TRUETYPE_WINDOWS; }

		FT_Face			FreeTypeFace() const;
		FT_Long			FaceIndex() const
							{ return fInfo.faceIndex; }
		const font_style_info& Info() const
							{ return fInfo; }

		status_t		UpdateFace(FT_Face face);

		FontManager*	Manager() const
							{ return fFontManager; }

		uint32			FontDataSize() const
							{ return fFontDataSize; }

		void 			SetFontData(FT_Byte* location, uint32 size);
		FT_Byte*  		FontData() const
							{ return fFontData; }

	private:
		friend class FontFamily;
		friend class FontManager;
		void			_Init();
		uint16			_TranslateStyleToFace(const char *name) const;
		void			_SetFontFamily(FontFamily* family, uint16 id);
	private:
		mutable FT_Face	fFreeTypeFace;
		mutable bool	fLazyFace;
		font_style_info	fInfo;
		BString			fName;
		BPath			fPath;
		node_ref		fNodeRef;

		BReference<FontFamily>
						fFamily;
		uint16			fID;

		BRect			fBounds;

		uint16			fFace;

		FT_Byte*		fFontData;
		uint32			fFontDataSize;
		FontManager*	fFontManager;
};

#endif	// FONT_STYLE_H_
