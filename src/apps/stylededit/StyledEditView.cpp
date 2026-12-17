/*
 * Copyright 2002-2007, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Mattias Sundblad
 *		Andrew Bachmann
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include "Constants.h"
#include "StyledEditView.h"

#include <ByteOrder.h>
#include <CharacterSet.h>
#include <CharacterSetRoster.h>
#include <DataIO.h>
#include <File.h>
#include <Message.h>
#include <Messenger.h>
#include <Node.h>
#include <Rect.h>
#include <TranslationUtils.h>
#include <TranslatorFormats.h>
#include <TranslatorRoster.h>
#include <UTF8.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


using namespace BPrivate;


/*!	Returns whether the text of the B_STYLED_TEXT_FORMAT stream in \a buffer
	contains a NUL byte. BTextView stops inserting text at the first one, so
	the rest of such a text would not be shown.
*/
static bool
styled_text_contains_nul(const uint8* buffer, size_t length)
{
	TranslatorStyledTextStreamHeader streamHeader;
	if (length < sizeof(streamHeader))
		return false;
	memcpy(&streamHeader, buffer, sizeof(streamHeader));

	uint64 offset = (uint64)B_BENDIAN_TO_HOST_INT32(
			streamHeader.header.header_size)
		+ B_BENDIAN_TO_HOST_INT32(streamHeader.header.data_size);
	TranslatorStyledTextTextHeader textHeader;
	if (length < offset + sizeof(textHeader))
		return false;
	memcpy(&textHeader, buffer + offset, sizeof(textHeader));

	offset += B_BENDIAN_TO_HOST_INT32(textHeader.header.header_size);
	if (offset > length)
		return false;

	uint64 textSize = B_BENDIAN_TO_HOST_INT32(textHeader.header.data_size);
	if (textSize > length - offset)
		textSize = length - offset;

	return memchr(buffer + offset, '\0', textSize) != NULL;
}


StyledEditView::StyledEditView(BRect viewFrame, BRect textBounds,
	BHandler* handler)
	:
	BTextView(viewFrame, "textview", textBounds, NULL, NULL,
		B_FOLLOW_ALL, B_FRAME_EVENTS | B_WILL_DRAW)
{
	SetViewUIColor(B_DOCUMENT_BACKGROUND_COLOR);
	SetLowUIColor(ViewUIColor());

	fMessenger = new BMessenger(handler);
	fSuppressChanges = false;
	fTruncated = false;

	// disallow most control characters
	for (uint32 i = 0; i < B_SPACE; ++i) {
		if (i != B_TAB && i != B_ENTER)
			this->DisallowChar(i);
	}
}


StyledEditView::~StyledEditView()
{
	delete fMessenger;
}


void
StyledEditView::FrameResized(float width, float height)
{
	BTextView::FrameResized(width, height);
}


void
StyledEditView::DeleteText(int32 start, int32 finish)
{
	if (!fSuppressChanges)
		fMessenger-> SendMessage(TEXT_CHANGED);

	BTextView::DeleteText(start, finish);
	_UpdateStatus();
}


void
StyledEditView::InsertText(const char* text, int32 length, int32 offset,
	const text_run_array* runs)
{
	if (!fSuppressChanges)
		fMessenger->SendMessage(TEXT_CHANGED);

	BTextView::InsertText(text, length, offset, runs);
	_UpdateStatus();
}


void
StyledEditView::Select(int32 start, int32 finish)
{
	fMessenger->SendMessage(start == finish ? DISABLE_ITEMS : ENABLE_ITEMS);
	BTextView::Select(start, finish);
	_UpdateStatus();
}


void
StyledEditView::Reset()
{
	fSuppressChanges = true;
	SetText("");
	fEncoding = "";
	fSuppressChanges = false;
}


void
StyledEditView::SetSuppressChanges(bool suppressChanges)
{
	fSuppressChanges = suppressChanges;
}


status_t
StyledEditView::GetStyledText(BPositionIO* stream, const char* forceEncoding)
{
	if (forceEncoding != NULL)
		fEncoding = strcmp(forceEncoding, "auto") != 0 ? forceEncoding : "";

	// Translate the stream here first, to find out whether its text contains
	// a NUL byte: BTextView would silently drop everything after it.
	BTranslatorRoster* roster = BTranslatorRoster::Default();
	if (roster == NULL)
		return B_ERROR;

	BMessage config;
	if (fEncoding.Length() > 0)
		config.AddString("be:encoding", fEncoding.String());

	BMallocIO styledText;
	if (roster->Translate(stream, NULL, &config, &styledText,
			B_STYLED_TEXT_FORMAT) != B_OK) {
		return B_BAD_TYPE;
	}

	fTruncated = styled_text_contains_nul(
		(const uint8*)styledText.Buffer(), styledText.BufferLength());

	styledText.Seek(0, SEEK_SET);

	fSuppressChanges = true;
	status_t result = BTranslationUtils::GetStyledText(&styledText, this,
		NULL, roster);
	fSuppressChanges = false;

	if (result != B_OK)
		return result;

	BNode* node = dynamic_cast<BNode*>(stream);
	if (node != NULL) {
		if (forceEncoding == NULL) {
			// get encoding
			if (node->ReadAttrString("be:encoding", &fEncoding) != B_OK) {
				// try to read as "int32"
				int32 encoding;
				ssize_t bytesRead = node->ReadAttr("be:encoding", B_INT32_TYPE, 0,
					&encoding, sizeof(encoding));
				if (bytesRead == (ssize_t)sizeof(encoding)) {
					if (encoding == 65535) {
						fEncoding = "UTF-8";
					} else {
						const BCharacterSet* characterSet
							= BCharacterSetRoster::GetCharacterSetByConversionID(encoding);
						if (characterSet != NULL)
							fEncoding = characterSet->GetName();
					}
				}
			}
		}
		// TODO: move those into BTranslationUtils::GetStyledText() as well?

		// restore alignment
		int32 align;
		ssize_t bytesRead = node->ReadAttr("alignment", 0, 0, &align, sizeof(align));
		if (bytesRead == (ssize_t)sizeof(align))
			SetAlignment((alignment)align);

		// restore wrapping
		bool wrap;
		bytesRead = node->ReadAttr("wrap", 0, 0, &wrap, sizeof(wrap));
		if (bytesRead == (ssize_t)sizeof(wrap)) {
			SetWordWrap(wrap);
			if (wrap == false) {
				BRect textRect;
				textRect = Bounds();
				textRect.OffsetTo(B_ORIGIN);
				textRect.InsetBy(TEXT_INSET, TEXT_INSET);
					// the width comes from stylededit R5. TODO: find a better way
				textRect.SetRightBottom(BPoint(1500.0, textRect.RightBottom().y));
				SetTextRect(textRect);
			}
		}
	}

	return result;
}


status_t
StyledEditView::WriteStyledEditFile(BFile* file)
{
	return BTranslationUtils::WriteStyledEditFile(this, file,
		fEncoding.String());
}


void
StyledEditView::SetEncoding(uint32 encoding)
{
	fEncoding = "";
	if (encoding == 0)
		return;

	const BCharacterSet* set 
		= BCharacterSetRoster::GetCharacterSetByFontID(encoding);

	if (set != NULL)
		fEncoding = set->GetName();
}


uint32
StyledEditView::GetEncoding() const
{
	if (fEncoding == "")
		return 0;

	const BCharacterSet* set = 
		BCharacterSetRoster::FindCharacterSetByName(fEncoding.String());
	if (set != NULL)
		return set->GetFontID();

	return 0;
}


void
StyledEditView::_UpdateStatus()
{
	int32 selStart, selFinish;
	GetSelection(&selStart, &selFinish);

	int32 line = CurrentLine();
	int32 lineStart = OffsetAt(line);

	int32 column = 1;
	int32 tabSize = (int32)ceilf(TabWidth() / StringWidth("s"));
	for (int i = lineStart; i < selStart; i++) {
		unsigned char ch = ByteAt(i);
		if ((ch & 0xC0) != 0x80) {
			if (ch == '\t')
				while (column % tabSize)
					column++;
			column++;
		}
	}

	BMessage message(UPDATE_STATUS);
	message.AddInt32("line", line + 1);
	message.AddInt32("column", column);
	message.AddString("encoding", fEncoding.String());
	fMessenger->SendMessage(&message);
}
