/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #11138: BAlert archived its text, type
	and buttons but its archive constructor never used them, so a BAlert
	instantiated from a shallow archive had no text view at all, and one
	from a deep archive lost its type and buttons.

	Archives an alert both ways, instantiates it and checks what came back.
*/


#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <TextView.h>

#include <stdio.h>
#include <string.h>


static int sFailures = 0;


static void
check(bool ok, const char* archive, const char* what)
{
	printf("%s: %s archive: %s\n", ok ? "ok" : "FAIL", archive, what);
	if (!ok)
		sFailures++;
}


static void
test(bool deep)
{
	const char* kind = deep ? "deep" : "shallow";
	BAlert* alert = new BAlert("title", "The alert text", "Cancel", "OK",
		NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);

	BMessage archive;
	status_t status = alert->Archive(&archive, deep);
	check(status == B_OK, kind, "Archive() succeeds");
	alert->Lock();
	alert->Quit();

	BArchivable* object = instantiate_object(&archive);
	BAlert* copy = dynamic_cast<BAlert*>(object);
	check(copy != NULL, kind, "instantiates a BAlert");
	if (copy == NULL)
		return;

	BTextView* textView = copy->TextView();
	check(textView != NULL, kind, "has a text view");
	check(textView != NULL && strcmp(textView->Text(), "The alert text") == 0,
		kind, "keeps the text");
	check(copy->Type() == B_WARNING_ALERT, kind, "keeps the type");
	check(copy->CountButtons() == 2, kind, "has two buttons");
	BButton* button = copy->ButtonAt(1);
	check(button != NULL && strcmp(button->Label(), "OK") == 0, kind,
		"second button is OK");

	copy->Lock();
	copy->Quit();
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-alert-archive-test");

	test(false);
	test(true);

	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}
