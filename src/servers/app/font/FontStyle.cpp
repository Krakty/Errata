/*
 * Copyright 2001-2008, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		DarkWyrm <bpmagic@columbus.rr.com>
 *		Axel Dörfler, axeld@pinc-software.de
 */

/**	Classes to represent font styles and families */


#include "FontFamily.h"
#include "FontManager.h"
#include "ServerFont.h"

#include <FontPrivate.h>

#include <Entry.h>

#include <Autolock.h>


static BLocker sFontLock("font lock");


/*!	\brief Fills in \a info from what \a face tells, the way a style for it
		would be set up.
*/
/*static*/ void
font_style_info::FromFace(FT_Face face, font_style_info& info)
{
	info.faceIndex = face->face_index;
	info.familyName = face->family_name;
	info.styleName = face->style_name;
	info.fixedWidth = FT_IS_FIXED_WIDTH(face);
	info.scalable = FT_IS_SCALABLE(face);
	info.hasKerning = FT_HAS_KERNING(face);
	info.fullAndHalfFixed = false;
	info.tunedCount = face->num_fixed_sizes;
	info.glyphCount = face->num_glyphs;
	info.charMapCount = face->num_charmaps;

	if (info.scalable) {
		info.height.ascent = (double)face->ascender / face->units_per_EM;
		info.height.descent = (double)-face->descender / face->units_per_EM;
			// FT2's descent numbers are negative. Be's is positive

		// FT2 doesn't provide a linegap, but according to the docs, we can
		// calculate it because height = ascending + descending + leading
		info.height.leading = (double)(face->height - face->ascender
			+ face->descender) / face->units_per_EM;
	} else {
		// We don't have global metrics, get them from a bitmap
		FT_Pos size = face->available_sizes[0].size;
		for (int i = 1; i < face->num_fixed_sizes; i++)
			size = max_c(size, face->available_sizes[i].size);
		FT_Set_Pixel_Sizes(face, 0, size / 64);
			// Size is encoded as 26.6 fixed point, while FT_Set_Pixel_Sizes
			// uses the integer unencoded value

		FT_Size_Metrics metrics = face->size->metrics;
		info.height.ascent = (double)metrics.ascender / size;
		info.height.descent = (double)-metrics.descender / size;
		info.height.leading = (double)(metrics.height - metrics.ascender
			+ metrics.descender) / size;
	}

	if (info.fixedWidth)
		return;

	// manually check if all applicable chars are the same width

	FT_Int32 loadFlags = FT_LOAD_NO_SCALE | FT_LOAD_TARGET_NORMAL;
	if (FT_Load_Char(face, (uint32)' ', loadFlags) != 0)
		return;

	int firstWidth = face->glyph->advance.x;
	for (uint32 c = ' ' + 1; c <= 0x7e; c++) {
		if (FT_Load_Char(face, c, loadFlags) != 0)
			return;

		if (face->glyph->advance.x != firstWidth)
			return;
	}

	info.fullAndHalfFixed = true;
}


/*!
	\brief Constructor
	\param filepath path to a font file
	\param face FreeType handle for the font file after it is loaded - it will
		   be kept open until the FontStyle is destroyed
*/
FontStyle::FontStyle(node_ref& nodeRef, const char* path, FT_Face face,
	FontManager* fontManager)
	:
	fFreeTypeFace(face),
	fLazyFace(false),
	fPath(path),
	fNodeRef(nodeRef),
	fFamily(NULL),
	fID(0),
	fBounds(0, 0, 0, 0),
	fFontData(NULL),
	fFontDataSize(0),
	fFontManager(fontManager)
{
	font_style_info::FromFace(face, fInfo);
	_Init();
}


/*!	\brief Constructor for a style known from \a info.

	The \a face, if given, is kept open until the FontStyle is destroyed.
	Without one, the font file is opened when the face is needed first.
*/
FontStyle::FontStyle(node_ref& nodeRef, const char* path, FT_Face face,
	const font_style_info& info, FontManager* fontManager)
	:
	fFreeTypeFace(face),
	fLazyFace(false),
	fInfo(info),
	fPath(path),
	fNodeRef(nodeRef),
	fFamily(NULL),
	fID(0),
	fBounds(0, 0, 0, 0),
	fFontData(NULL),
	fFontDataSize(0),
	fFontManager(fontManager)
{
	_Init();
}


void
FontStyle::_Init()
{
	fName = fInfo.styleName;
	fName.Truncate(B_FONT_STYLE_LENGTH);
		// make sure this style can be found using the Be API
	fFace = _TranslateStyleToFace(fInfo.styleName.String());
}


/*!	Faces opened on demand use a FreeType library of their own: they are
	opened from any thread that draws, and a library must not be used by
	two threads at once.
*/
static BLocker sLazyFaceLock("lazy font faces");
static FT_Library sLazyFaceLibrary = NULL;


/*!	\brief Returns the FreeType face of this style, opening the font file
		first if it isn't open yet.
	\return The face, or \c NULL if the font file couldn't be opened.
*/
FT_Face
FontStyle::FreeTypeFace() const
{
	if (fFreeTypeFace != NULL)
		return fFreeTypeFace;

	BAutolock locker(sLazyFaceLock);
	if (fFreeTypeFace != NULL)
		return fFreeTypeFace;

	if (sLazyFaceLibrary == NULL && FT_Init_FreeType(&sLazyFaceLibrary) != 0) {
		sLazyFaceLibrary = NULL;
		return NULL;
	}

	FT_Face face;
	if (FT_New_Face(sLazyFaceLibrary, fPath.Path(), fInfo.faceIndex, &face)
			!= 0) {
		return NULL;
	}

	if (!fInfo.scalable) {
		// as the style was set up with (see font_style_info::FromFace())
		FT_Pos size = face->available_sizes[0].size;
		for (int i = 1; i < face->num_fixed_sizes; i++)
			size = max_c(size, face->available_sizes[i].size);
		FT_Set_Pixel_Sizes(face, 0, size / 64);
	}

	fLazyFace = true;
	fFreeTypeFace = face;
	return face;
}


FontStyle::~FontStyle()
{
	// make sure the font server is ours
	if (fFamily.IsSet() && fFontManager->Lock()) {
		fFontManager->RemoveStyle(this);
		fFontManager->Unlock();
	}

	if (fLazyFace) {
		BAutolock locker(sLazyFaceLock);
		FT_Done_Face(fFreeTypeFace);
	} else if (fFreeTypeFace != NULL)
		FT_Done_Face(fFreeTypeFace);

	if (fFontData != NULL)
		free(fFontData);
}


bool
FontStyle::Lock()
{
	return sFontLock.Lock();
}


void
FontStyle::Unlock()
{
	sFontLock.Unlock();
}


void
FontStyle::GetHeight(float size, font_height& height) const
{
	height.ascent = fInfo.height.ascent * size;
	height.descent = fInfo.height.descent * size;
	height.leading = fInfo.height.leading * size;
}


/*!
	\brief Returns the path to the style's font file
	\return The style's font file path
*/
const char*
FontStyle::Path() const
{
	return fPath.Path();
}


/*!
	\brief Updates the path of the font style in case the style
		has been moved around.
*/
void
FontStyle::UpdatePath(const node_ref& parentNodeRef)
{
	entry_ref ref;
	ref.device = parentNodeRef.device;
	ref.directory = parentNodeRef.node;
	ref.set_name(fPath.Leaf());

	fPath.SetTo(&ref);
}


/*!
	\brief Unlike BFont::Flags() this returns the extra flags field as used
		in the private part of BFont.
*/
uint32
FontStyle::Flags() const
{
	uint32 flags = uint32(Direction()) << B_PRIVATE_FONT_DIRECTION_SHIFT;

	if (IsFixedWidth())
		flags |= B_IS_FIXED;
	if (IsFullAndHalfFixed())
		flags |= B_PRIVATE_FONT_IS_FULL_AND_HALF_FIXED;
	if (TunedCount() > 0)
		flags |= B_HAS_TUNED_FONT;
	if (HasKerning())
		flags |= B_PRIVATE_FONT_HAS_KERNING;

	return flags;
}


/*!
	\brief Updates the given face to match the one from this style

	The specified font face often doesn't match the exact face of
	a style. This method will preserve the attributes of the face
	that this style does not alter, and will only update the
	attributes that matter to this style.
	The font renderer could then emulate the other face attributes
	taking this style as a base.
*/
uint16
FontStyle::PreservedFace(uint16 face) const
{
	// TODO: make this better
	face &= ~(B_REGULAR_FACE | B_BOLD_FACE | B_ITALIC_FACE | B_CONDENSED_FACE
		| B_LIGHT_FACE | B_HEAVY_FACE);
	face |= Face();

	return face;
}


status_t
FontStyle::UpdateFace(FT_Face face)
{
	if (!sFontLock.IsLocked()) {
		debugger("UpdateFace() called without having locked FontStyle!");
		return B_ERROR;
	}

	// we only accept the face if it hasn't change its style

	BString name = face->style_name;
	name.Truncate(B_FONT_STYLE_LENGTH);

	if (name != fName)
		return B_BAD_VALUE;

	if (fLazyFace) {
		BAutolock locker(sLazyFaceLock);
		FT_Done_Face(fFreeTypeFace);
	} else if (fFreeTypeFace != NULL)
		FT_Done_Face(fFreeTypeFace);
	fLazyFace = false;
	fFreeTypeFace = face;
	return B_OK;
}


void
FontStyle::_SetFontFamily(FontFamily* family, uint16 id)
{
	if (fFamily.IsSet())
		fFamily->RemoveStyle(this);

	fFamily.SetTo(family);
	fID = id;
}


uint16
FontStyle::_TranslateStyleToFace(const char* name) const
{
	if (name == NULL)
		return 0;

	BString string(name);
	uint16 face = 0;

	if (string.IFindFirst("bold") >= 0)
		face |= B_BOLD_FACE;

	if (string.IFindFirst("italic") >= 0
		|| string.IFindFirst("oblique") >= 0)
		face |= B_ITALIC_FACE;

	if (string.IFindFirst("condensed") >= 0)
		face |= B_CONDENSED_FACE;

	if (string.IFindFirst("light") >= 0
		|| string.IFindFirst("thin") >= 0)
		face |= B_LIGHT_FACE;

	if (string.IFindFirst("heavy") >= 0
		|| string.IFindFirst("black") >= 0)
		face |= B_HEAVY_FACE;

	if (face == 0)
		return B_REGULAR_FACE;

	return face;
}


void
FontStyle::SetFontData(FT_Byte* location, uint32 size)
{
	// if memory was already allocated here, we should free it so it's not leaked
	if (fFontData != NULL)
		free(fFontData);

	fFontDataSize = size;
	fFontData = location;
}
