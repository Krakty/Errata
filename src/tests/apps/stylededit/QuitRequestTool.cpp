/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Helper of quit_alert_test.sh (ticket #16580): asks an application to
	quit the way a user or the shutdown process does, and looks at and
	answers its alerts without the help of the application, whose threads
	may be waiting for those alerts.

	Usage: StyledEditQuitRequestTool <command> <application signature> ...
		list			the visible windows of the application as the
						app_server knows them: "<left> <top> <right>
						<bottom> <title>"
		press <title> <index> <button>
						presses a button of the index-th window with that
						title, which is an alert
		quit			sends B_QUIT_REQUESTED and does not wait, like
						ProcessController or the Deskbar
		shutdown		sends B_QUIT_REQUESTED as the shutdown process does,
						waits for the reply and prints its "result"
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Message.h>
#include <Messenger.h>
#include <Roster.h>

#include <MessengerPrivate.h>
#include <WindowInfo.h>


static const uint32 kAlertButtonMessage = 'ALTB';


// Calls the function for each visible window of the team, with its index
// among the windows of the same title.
template<typename Function>
static void
for_each_window(team_id team, Function& function)
{
	int32 count;
	int32* tokens = get_token_list(team, &count);
	if (tokens == NULL)
		return;

	for (int32 i = 0; i < count; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == NULL)
			continue;
		if (info->team == team && info->show_hide_level <= 0) {
			int32 index = 0;
			for (int32 k = 0; k < i; k++) {
				client_window_info* other = get_window_info(tokens[k]);
				if (other == NULL)
					continue;
				if (other->team == team && other->show_hide_level <= 0
					&& strcmp(other->name, info->name) == 0) {
					index++;
				}
				free(other);
			}
			function(info, index);
		}
		free(info);
	}
	free(tokens);
}


struct PrintWindow {
	void operator()(client_window_info* info, int32 index)
	{
		printf("%d %d %d %d %s\n", (int)info->window_left,
			(int)info->window_top, (int)info->window_right,
			(int)info->window_bottom, info->name);
	}
};


struct PressButton {
	const char*	title;
	int32		index;
	int32		button;
	bool		pressed;

	void operator()(client_window_info* info, int32 index)
	{
		if (strcmp(info->name, title) != 0 || index != this->index)
			return;

		BMessenger window;
		BMessenger::Private(window).SetTo(info->team, info->client_port,
			info->client_token);
		BMessage message(kAlertButtonMessage);
		message.AddInt32("which", button);
		pressed = window.SendMessage(&message) == B_OK;
	}
};


class ToolApplication : public BApplication {
public:
	ToolApplication()
		:
		BApplication("application/x-vnd.Errata-QuitRequestTool")
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != B_REPLY) {
			BApplication::MessageReceived(message);
			return;
		}

		bool result;
		if (message->FindBool("result", &result) == B_OK)
			printf("result=%s\n", result ? "true" : "false");
		else
			printf("reply without a result\n");
		Quit();
	}
};


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s list|press|quit|shutdown <signature> "
			"[<title> <index> <button>]\n", argv[0]);
		return 2;
	}

	ToolApplication app;

	team_id team = be_roster->TeamFor(argv[2]);
	if (team < 0) {
		printf("not running\n");
		return 1;
	}

	if (strcmp(argv[1], "list") == 0) {
		PrintWindow print;
		for_each_window(team, print);
		return 0;
	}

	if (strcmp(argv[1], "press") == 0 && argc == 6) {
		PressButton press;
		press.title = argv[3];
		press.index = atoi(argv[4]);
		press.button = atoi(argv[5]);
		press.pressed = false;
		for_each_window(team, press);
		printf(press.pressed ? "pressed\n" : "no such window\n");
		return press.pressed ? 0 : 1;
	}

	BMessenger application(NULL, team);
	if (strcmp(argv[1], "quit") == 0) {
		status_t status = application.SendMessage(B_QUIT_REQUESTED);
		printf("sent: %s\n", strerror(status));
		return status == B_OK ? 0 : 1;
	}

	if (strcmp(argv[1], "shutdown") == 0) {
		// like the registrar: the reply is sent to a messenger, nobody
		// waits in the message itself
		BMessage request(B_QUIT_REQUESTED);
		request.AddBool("_shutdown_", true);
		status_t status = application.SendMessage(&request, be_app_messenger);
		if (status != B_OK) {
			printf("not sent: %s\n", strerror(status));
			return 1;
		}
		app.Run();
		return 0;
	}

	fprintf(stderr, "unknown command\n");
	return 2;
}
