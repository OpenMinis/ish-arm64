// Minis for Windows: the file deletion guard's production hook.
//
// The app (minis.exe) decides whether a delete in a protected folder may go
// ahead, and keeps the Trash. ish.exe runs in a process of its own, so the
// fakefs guard and commit hooks ask it over a named pipe - one connection per
// question, one JSON line each way (the Android port's delete_guard does the
// same over a socket). Configured by minis.exe through ish.exe's environment:
//
//   MINIS_GUARD_PIPE=\\.\pipe\<name>   where to ask; unset = no guard at all
//   MINIS_GUARD_ROOTS=/a:?/b:...       guest path prefixes that are asked
//                                      about; '?' marks a watch-only root
//                                      (asked, but let through when the app
//                                      cannot be reached)
//   MINIS_GUARD_RUN=<id>               the command this ish.exe runs, echoed
//                                      in every question
//   MINIS_GUARD_SCOPE=<n>              FAKEFS_GUARD_SCOPE_* bits (default 3)
//   MINIS_GUARD_PLAIN=/a:/b            plain-rootfs prefixes guarded too
//   MINIS_GUARD_TRASH=1                offer allowed removals to the app's
//                                      Trash (the commit hook)
//
// Question:  {"v":1,"kind":"ask"|"commit","op":1,"guest":"..","host":"..",
//             "src":"..","dir":0,"routed":0,"pid":1,"tgid":1,"run":"..",
//             "stat":1,"mode":420,"uid":0,"gid":0}
// Answer:    {"verdict":<n>[,"cache":"/guest/prefix"][,"ttl":<ms>]}
//   ask:    FAKEFS_GUARD_* (0 proceed, 1 proceed-waited, -1 deny, -2 EINTR,
//           |0x10 the app may take the file for its Trash); "cache" lets
//           later deletes under that prefix through without asking, for
//           "ttl" ms (0: while this ish.exe lives).
//   commit: FAKEFS_COMMIT_DELETE (0) / FAKEFS_COMMIT_REMOVED (1, the app
//           moved it away) / -1 deny / -2 EINTR.
// The app cannot be asked (no pipe, a broken answer): deny, or proceed for a
// watch-only root; a commit falls back to deleting as usual.
#ifndef MINIS_GUARD_H
#define MINIS_GUARD_H

// Installs the hooks when MINIS_GUARD_PIPE is set. Returns whether it did.
int minis_guard_install(void);

#endif
