/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * An application that Deskbar lists and that does nothing, for the Deskbar
 * tests that kill the app_server: it does not connect to the app_server, so
 * it can be started while there is none, and it stays when the app_server
 * is gone. Ends when it is asked to quit, or killed.
 */


#include <Server.h>


int
main()
{
	status_t status = B_OK;
	BServer app("application/x-vnd.RenkuOS-DeskbarIdleTeam", false, &status);
	if (status != B_OK)
		return 1;

	app.Run();
	return 0;
}
