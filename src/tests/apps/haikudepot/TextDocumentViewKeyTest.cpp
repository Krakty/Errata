/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Sends B_KEY_DOWN messages, as the input_server produces them, to a
	TextDocumentView in a window and checks which text ends up in the
	document. The view must act on "bytes", like BTextView does, and not on
	"raw_char":
	- numeric keypad with Num Lock on: bytes "7", raw_char B_HOME (#18143),
	- characters confirmed in the input method's bottomline window: bytes
	  "日", raw_char B_ENTER (#17320).

	Run it in a desktop session; it prints PASS or FAIL and exits 0 or 1.
*/


#include <Application.h>
#include <InterfaceDefs.h>
#include <Window.h>

#include <stdio.h>
#include <string.h>

#include "MarkupParser.h"
#include "TextDocumentView.h"
#include "TextEditor.h"


struct KeyCase {
	const char*	name;
	const char*	bytes;
	int32		rawChar;
};


static const KeyCase kKeys[] = {
	// keypad 7 8 9 4 5 6 1 2 3 0 with Num Lock: the raw (unshifted) chars
	// are the cursor keys
	{ "keypad 7", "7", B_HOME },
	{ "keypad 8", "8", B_UP_ARROW },
	{ "keypad 9", "9", B_PAGE_UP },
	{ "keypad 4", "4", B_LEFT_ARROW },
	{ "keypad 5", "5", '5' },
	{ "keypad 6", "6", B_RIGHT_ARROW },
	{ "keypad 1", "1", B_END },
	{ "keypad 2", "2", B_DOWN_ARROW },
	{ "keypad 3", "3", B_PAGE_DOWN },
	{ "keypad 0", "0", B_INSERT },
	// input method bottomline window (BottomlineWindow.cpp)
	{ "input method", "日", 0xa },
	{ "input method", "本", 0xa },
	// plain keys must still work
	{ "letter", "a", 'a' },
	{ "backspace", "\x08", B_BACKSPACE },
	{ "enter", "\n", B_ENTER },
	{ "letter", "b", 'b' },
};

static const char* kExpected = "7894561230日本\nb";


static int sResult = 1;


class KeyTestWindow : public BWindow {
public:
	KeyTestWindow()
		:
		BWindow(BRect(50, 50, 450, 250), "TextDocumentView key test",
			B_TITLED_WINDOW, 0)
	{
		fView = new TextDocumentView("text");
		fView->SetResizingMode(B_FOLLOW_ALL);
		fView->ResizeTo(Bounds().Width(), Bounds().Height());
		AddChild(fView);

		MarkupParser parser;
		fDocument = parser.CreateDocumentFromMarkup("");
		fView->SetTextDocument(fDocument);
		fView->SetTextEditor(TextEditorRef(new TextEditor(), true));
		fView->MakeFocus();
	}

	void SendKeys()
	{
		for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); i++) {
			BMessage message(B_KEY_DOWN);
			message.AddInt64("when", system_time());
			message.AddInt32("key", 0);
			message.AddInt32("modifiers", 0);
			message.AddInt32("raw_char", kKeys[i].rawChar);
			message.AddString("bytes", kKeys[i].bytes);
			for (size_t j = 0; j < strlen(kKeys[i].bytes); j++)
				message.AddInt8("byte", kKeys[i].bytes[j]);
			PostMessage(&message, fView);
		}

		// handled after the key messages in the window's queue
		PostMessage('chck');
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != 'chck') {
			BWindow::MessageReceived(message);
			return;
		}

		BString text = fDocument->Text();
		// TextDocument::Text() may end with the last paragraph's newline
		if (text.EndsWith("\n"))
			text.Truncate(text.Length() - 1);

		if (text == kExpected) {
			printf("PASS: document is \"%s\"\n", text.String());
			sResult = 0;
		} else {
			printf("FAIL: expected \"%s\", document is \"%s\"\n", kExpected,
				text.String());
		}
		fflush(stdout);
		be_app->PostMessage(B_QUIT_REQUESTED);
	}

private:
	TextDocumentView*	fView;
	TextDocumentRef		fDocument;
};


class KeyTestApp : public BApplication {
public:
	KeyTestApp()
		:
		BApplication("application/x-vnd.RenkuOS-TextDocumentViewKeyTest")
	{
	}

	virtual void ReadyToRun()
	{
		KeyTestWindow* window = new KeyTestWindow();
		window->Show();
		window->SendKeys();
	}
};


int
main()
{
	KeyTestApp app;
	app.Run();
	return sResult;
}
