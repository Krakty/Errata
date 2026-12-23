/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Haiku ticket #8050: a query template "by attribute" stored the selected
	attribute and operator as the labels of their menu items, which are
	translated. Saved in one language and opened in another, the template
	lost the operator (and the attribute, where its label differs).

	Run without arguments, the test runs itself twice, since a program gets
	its translations in the language it starts with:
	 - "save de" switches to German, opens a Find window on an empty
	   template, selects "Name" / "starts with" there (whatever the German
	   labels are), enters a search text and lets the window save its state;
	 - "check en" switches to English, opens a Find window on the saved
	   template and checks what is selected. A second window, opened on a
	   copy of the state without the language-independent fields and with
	   English labels, checks that state written by older versions is
	   still restored by label.
	Each run restores the system's preferred languages when it is done.

	FindPanel is used outside of Tracker here; the windows are never shown.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include <Application.h>
#include <DataIO.h>
#include <Entry.h>
#include <File.h>
#include <fs_attr.h>
#include <LocaleRoster.h>
#include <Menu.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Message.h>
#include <MutableLocaleRoster.h>
#include <NodeInfo.h>
#include <Path.h>
#include <Query.h>
#include <String.h>
#include <TextControl.h>

#include "Attributes.h"
#include "FindPanel.h"
#include "MimeTypes.h"


using namespace BPrivate;


static const char* const kTemplatePath = "/tmp/query-template-locale-test";
static const char* const kLegacyPath
	= "/tmp/query-template-locale-test-legacy";
static const char* const kSearchText = "foo";


struct Selection {
	BString	attribute;
	BString	attributeLabel;
	int32	op;
	BString	opLabel;
	BString	text;
};


static bool
create_template(const char* path, entry_ref* ref)
{
	BEntry(path).Remove();
	BFile file(path, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK
		|| BNodeInfo(&file).SetType(B_QUERY_TEMPLATE_MIMETYPE) != B_OK) {
		return false;
	}
	return get_ref_for_path(path, ref) == B_OK;
}


static BMenu*
attribute_menu(FindWindow* window)
{
	BMenuField* field
		= dynamic_cast<BMenuField*>(window->FindView("MenuField"));
	return field != NULL ? field->Menu() : NULL;
}


/*!	Marks the item of \a menu whose message has the given value (string
	\a field if \a string is given, int32 \a field otherwise) and unmarks
	the others.
*/
static BMenuItem*
mark_item(BMenu* menu, const char* field, const char* string, int32 number)
{
	BMenuItem* found = NULL;
	for (int32 i = 0; BMenuItem* item = menu->ItemAt(i); i++) {
		bool matches = false;
		if (item->Message() != NULL) {
			const char* itemString;
			int32 itemNumber;
			if (string != NULL) {
				matches = item->Message()->FindString(field, &itemString)
						== B_OK
					&& strcmp(itemString, string) == 0;
			} else {
				matches = item->Message()->FindInt32(field, &itemNumber)
						== B_OK
					&& itemNumber == number;
			}
		}
		item->SetMarked(matches && found == NULL);
		if (matches && found == NULL)
			found = item;
	}
	return found;
}


static bool
get_selection(FindWindow* window, Selection& selection)
{
	selection.op = -1;

	BMenu* menu = attribute_menu(window);
	BTextControl* text
		= dynamic_cast<BTextControl*>(window->FindView("TextEntry0"));
	if (menu == NULL || text == NULL)
		return false;
	selection.text = text->Text();

	BMenuItem* item = menu->FindMarked();
	if (item == NULL)
		return true;
	selection.attributeLabel = item->Label();
	const char* attribute;
	if (item->Message() != NULL
		&& item->Message()->FindString("name", &attribute) == B_OK) {
		selection.attribute = attribute;
	}

	BMenu* submenu = item->Submenu();
	item = submenu != NULL ? submenu->FindMarked() : NULL;
	if (item != NULL) {
		selection.opLabel = item->Label();
		if (item->Message() != NULL)
			item->Message()->FindInt32("operator", &selection.op);
	}
	return true;
}


static void
print_selection(const char* what, const Selection& selection)
{
	printf("%s: attribute \"%s\" (\"%s\"), operator %" B_PRId32
		" (\"%s\"), text \"%s\"\n", what, selection.attributeLabel.String(),
		selection.attribute.String(), selection.op, selection.opLabel.String(),
		selection.text.String());
}


static bool
check_selection(const char* what, const Selection& selection)
{
	print_selection(what, selection);
	bool pass = selection.attribute == "name"
		&& selection.op == B_BEGINS_WITH
		&& selection.text == kSearchText;
	printf("%s: %s\n", pass ? "PASS" : "FAIL", what);
	return pass;
}


//!	Opens a Find window on \a ref without showing it and reads its state.
static bool
restored_selection(const entry_ref& ref, Selection& selection)
{
	FindWindow* window = new FindWindow(&ref);
	window->Lock();
	bool result = get_selection(window, selection);
	window->Quit();
	return result;
}


static int
save_template()
{
	entry_ref ref;
	if (!create_template(kTemplatePath, &ref)) {
		printf("could not create the template file\n");
		return 2;
	}

	Selection saved;
	bool ok = false;

	FindWindow* window = new FindWindow(&ref);
	window->Lock();

	BMessage byAttribute(kByAttributeItem);
	window->BackgroundView()->MessageReceived(&byAttribute);

	BMenu* menu = attribute_menu(window);
	BTextControl* text
		= dynamic_cast<BTextControl*>(window->FindView("TextEntry0"));
	BMenuItem* item = menu != NULL ? mark_item(menu, "name", "name", 0) : NULL;
	if (item != NULL && item->Submenu() != NULL && text != NULL
		&& mark_item(item->Submenu(), "operator", NULL, B_BEGINS_WITH)
			!= NULL) {
		text->SetText(kSearchText);
		ok = get_selection(window, saved);

		BFile file(&ref, B_READ_WRITE);
		window->BackgroundView()->SaveWindowState(&file, false);
	}
	window->Quit();

	if (!ok) {
		printf("could not set up the Find window\n");
		return 2;
	}
	print_selection("saved", saved);
	return 0;
}


static int
check_template()
{
	entry_ref ref;
	entry_ref legacyRef;
	if (get_ref_for_path(kTemplatePath, &ref) != B_OK
		|| !create_template(kLegacyPath, &legacyRef)) {
		printf("could not open the template files\n");
		return 2;
	}

	// the label the operator was saved with
	BFile file(&ref, B_READ_ONLY);
	BMessage state;
	BString savedLabel;
	attr_info info;
	if (file.GetAttrInfo(kAttrQueryInitialAttrs, &info) == B_OK) {
		char* buffer = new char[info.size];
		if (file.ReadAttr(kAttrQueryInitialAttrs, B_MESSAGE_TYPE, 0, buffer,
				info.size) == info.size
			&& state.Unflatten(buffer) == B_OK) {
			state.FindString("subMenuSelection", &savedLabel);
		}
		delete[] buffer;
	}

	Selection restored;
	if (!restored_selection(ref, restored)) {
		printf("could not open the Find window\n");
		return 2;
	}
	bool pass = check_selection("template opened in another language",
		restored);
	if (savedLabel.IsEmpty() || savedLabel == restored.opLabel) {
		printf("the operator is called \"%s\" both where the template was "
			"saved and here: the test did not test anything\n",
			savedLabel.String());
		return 2;
	}

	// What a version without the language-independent fields wrote in this
	// language. The labels are those of the menu items, whatever was
	// restored above.
	FindWindow* window = new FindWindow(&ref);
	window->Lock();
	Selection current;
	BMenu* menu = attribute_menu(window);
	BMenuItem* item = menu != NULL ? mark_item(menu, "name", "name", 0) : NULL;
	bool ok = item != NULL && item->Submenu() != NULL
		&& mark_item(item->Submenu(), "operator", NULL, B_BEGINS_WITH) != NULL
		&& get_selection(window, current);
	window->Quit();
	if (!ok) {
		printf("could not set up the Find window\n");
		return 2;
	}

	BFile legacyFile(&legacyRef, B_READ_WRITE);
	int32 mode = 0;
	int32 count = 0;
	file.ReadAttr(kAttrQueryInitialMode, B_INT32_TYPE, 0, &mode, sizeof(mode));
	file.ReadAttr(kAttrQueryInitialNumAttrs, B_INT32_TYPE, 0, &count,
		sizeof(count));
	legacyFile.WriteAttr(kAttrQueryInitialMode, B_INT32_TYPE, 0, &mode,
		sizeof(mode));
	legacyFile.WriteAttr(kAttrQueryInitialNumAttrs, B_INT32_TYPE, 0, &count,
		sizeof(count));
	BMessage legacyState;
	legacyState.AddString("menuSelection", current.attributeLabel);
	legacyState.AddString("subMenuSelection", current.opLabel);
	legacyState.AddString("attrViewText", kSearchText);
	BMallocIO buffer;
	legacyState.Flatten(&buffer);
	legacyFile.WriteAttr(kAttrQueryInitialAttrs, B_MESSAGE_TYPE, 0,
		buffer.Buffer(), buffer.BufferLength());

	Selection legacy;
	pass = restored_selection(legacyRef, legacy)
		&& check_selection("state without attribute name and operator code, "
			"same language", legacy)
		&& pass;

	BEntry(kLegacyPath).Remove();
	return pass ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 1) {
		BString command;
		command.SetToFormat("\"%s\" save de", argv[0]);
		int result = system(command.String());
		if (result == 0) {
			command.SetToFormat("\"%s\" check en", argv[0]);
			result = system(command.String());
		}
		BEntry(kTemplatePath).Remove();

		if (result == 0) {
			printf("PASS: a query template is restored independent of the "
				"language\n");
			return 0;
		}
		if (WIFEXITED(result) && WEXITSTATUS(result) == 1) {
			printf("FAIL\n");
			return 1;
		}
		printf("the test could not be run\n");
		return 2;
	}

	if (argc != 3) {
		fprintf(stderr, "usage: %s [ (save | check) <language> ]\n", argv[0]);
		return 2;
	}

	BApplication app("application/x-vnd.Errata-query-template-locale-test");

	BMessage languages;
	BLocaleRoster::Default()->GetPreferredLanguages(&languages);

	BMessage language;
	language.AddString("language", argv[2]);
	MutableLocaleRoster::Default()->SetPreferredLanguages(&language);

	int result = strcmp(argv[1], "save") == 0
		? save_template() : check_template();

	MutableLocaleRoster::Default()->SetPreferredLanguages(&languages);
	return result;
}
