/*
 * Copyright 2001-2015, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ingo Weinhold (bonefish@users.sf.net)
 */


//! Access class for BRoster members


#include <RosterPrivate.h>

#include <Roster.h>

#include <locks.h>


/*!	\class BRoster::Private
	\brief Class used to access private BRoster members.

	This way, the only friend BRoster needs is this class.
*/


/*!	\brief Initializes the roster.

	\param mainMessenger A BMessenger targeting the registrar application.
	\param mimeMessenger A BMessenger targeting the MIME manager.
*/
void
BRoster::Private::SetTo(BMessenger mainMessenger, BMessenger mimeMessenger)
{
	if (fRoster != NULL) {
		fRoster->fMessenger = mainMessenger;
		fRoster->fMimeMessenger = mimeMessenger;
		fRoster->fMimeMessengerInitOnce = INIT_ONCE_INITIALIZED;
	}
}


/*!	\brief Sends a message to the registrar.

	\a mime specifies whether to send the message to the roster or to the
	MIME data base service.
	If \a reply is not \c NULL, the function waits for a reply.

	\param message The message to be sent.
	\param reply A pointer to a pre-allocated BMessage into which the reply
		   message will be copied. May be \c NULL.
	\param mime \c true, if the message should be sent to the MIME data base
		   service, \c false for the roster.
	\return
	- \c B_OK: Everything went fine.
	- \c B_BAD_VALUE: \c NULL \a message.
	- \c B_NO_INIT: the roster is \c NULL.
	- another error code
*/
status_t
BRoster::Private::SendTo(BMessage *message, BMessage *reply, bool mime)
{
	if (message == NULL)
		return B_BAD_VALUE;
	if (fRoster == NULL)
		return B_NO_INIT;

	const BMessenger& registrar = RegistrarMessenger(fRoster);
	const BMessenger& messenger = mime
		? fRoster->_MimeMessenger() : registrar;
	if (messenger.IsTargetLocal())
		return B_BAD_VALUE;

	return reply != NULL
		? messenger.SendMessage(message, reply)
		: messenger.SendMessage(message);
}


/*static*/ const BMessenger&
BRoster::Private::RegistrarMessenger(const BRoster* constRoster)
{
	BRoster* roster = const_cast<BRoster*>(constRoster);
	if (roster->fNoRegistrar || roster->fMessenger.IsValid())
		return roster->fMessenger;

	// The registrar is gone (or not there yet): a restarted registrar has
	// a new port. Every team needs that, not only the applications that
	// are told about the restart (the launch_daemons launch through us).
	roster->_InitMessenger();
	if (roster->fMessenger.IsValid()) {
		roster->fMimeMessenger = BMessenger();
		atomic_set(&roster->fMimeMessengerInitOnce, INIT_ONCE_UNINITIALIZED);
	}
	return roster->fMessenger;
}


/*!	\brief Returns whether the roster's messengers are valid.

	\a mime specifies whether to check the roster messenger or the one of
	the MIME data base service.

	\param mime \c true, if the MIME data base service messenger should be
		   checked, \c false for the roster messenger.
	\return \true, if the selected messenger is valid, \c false otherwise.
*/
bool
BRoster::Private::IsMessengerValid(bool mime) const
{
	return fRoster != NULL && (mime ? fRoster->_MimeMessenger().IsValid()
		: fRoster->fMessenger.IsValid());
}


/*!	\brief Initializes the global be_roster variable.

	Called before the global constructors are invoked.
*/
void
BRoster::Private::InitBeRoster()
{
	be_roster = new BRoster;
}


/*!	\brief Deletes the global be_roster.

	Called after the global destructors are invoked.
*/
void
BRoster::Private::DeleteBeRoster()
{
	delete be_roster;
}
