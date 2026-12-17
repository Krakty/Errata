/*
 * Copyright 2010, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef WINDOW_STACK_H
#define WINDOW_STACK_H


#include <Window.h>


class BWindowStack {
public:
								BWindowStack(BWindow* window);
								~BWindowStack();

			status_t			AddWindow(const BWindow* window);
			status_t			AddWindow(const BMessenger& window);
			status_t			AddWindowAt(const BWindow* window,
									int32 position);
			status_t			AddWindowAt(const BMessenger& window,
									int32 position);

			status_t			RemoveWindow(const BWindow* window);
			status_t			RemoveWindow(const BMessenger& window);
			status_t			RemoveWindowAt(int32 position,
									BMessenger* window = NULL);

			int32				CountWindows();

			status_t			WindowAt(int32 position,
								BMessenger& messenger);
			bool				HasWindow(const BWindow* window);
			bool				HasWindow(const BMessenger& window);

private:
								BWindowStack(const BWindowStack& other);
			BWindowStack&		operator=(const BWindowStack& other);

			status_t			_AttachMessenger(BPrivate::PortLink* link,
									const BMessenger& window);
			status_t			_ReadMessenger(BPrivate::PortLink* link,
									BMessenger& window);
			status_t			_StartMessage(BPrivate::PortLink* link,
									int32 what);

			BMessenger*			fWindow;
				// the window whose app_server link the stack uses (a
				// pointer, so that the class keeps its size)
};


#endif
