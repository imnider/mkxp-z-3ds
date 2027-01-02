// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: remote control for tests (only in builds with -DPORTALXP_REMOTE=ON, never in releases).
// A PC on the same network can hold buttons, take pictures of the screens, read and write files under
// sdmc:/portal-xp/ and restart the app. See remote3ds.cpp for the protocol.
#ifndef PORTALXP_REMOTE3DS_H
#define PORTALXP_REMOTE3DS_H

#include <string>

#ifdef PORTALXP_REMOTE
void portalxpRemoteStart(const std::string &gameDir); // does nothing without sdmc:/portal-xp/remote.key
void portalxpRemoteStop();
unsigned portalxpRemoteKeys(); // buttons held from the PC (KEY_*)
bool portalxpRemoteQuit();     // the PC asked to close or restart
// A copy of the saves of a game, made the first time, so that tests never touch the real ones
std::string portalxpRemoteSaves(const std::string &saves);
// Lines between the PC and a script of the game (PortalXPRemote in Ruby)
bool portalxpRemoteMessage(std::string &out);
void portalxpRemoteReply(const std::string &text);
#else
inline void portalxpRemoteStart(const std::string &) {}
inline void portalxpRemoteStop() {}
inline unsigned portalxpRemoteKeys() { return 0; }
inline bool portalxpRemoteQuit() { return false; }
inline std::string portalxpRemoteSaves(const std::string &saves) { return saves; }
#endif

#endif // PORTALXP_REMOTE3DS_H
