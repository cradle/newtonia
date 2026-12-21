// The libdatachannel handles this process has open, kept so net_shutdown()
// can delete them itself before it asks the library to stop.
//
// rtcCleanup() destroys whatever is still open while it holds the C API's
// one mutex, and a connection, channel or socket destroyed there reports
// "closed" through a callback wrapper that takes the same mutex on the same
// thread: the cleanup never returns (NETPLAY.md, "Quitting with something
// open"). The window's close button quits through exit() with the game's
// state still alive, so every room, join and game in progress left handles
// for that path. rtcDelete* closes a handle first and destroys it outside
// the mutex, which is the route every ordinary close already takes.
//
// Every rtcCreate* (and every channel adopted from the library) is paired
// with rtc_handle_opened, and every rtcDelete* with rtc_handle_closed.
// Both are safe from any thread. Defined in net_transport_rtc.cpp.

#ifndef NET_RTC_HANDLES_H
#define NET_RTC_HANDLES_H

enum RtcHandleKind {
  RTC_HANDLE_CHANNEL,  // a data channel
  RTC_HANDLE_PEER,     // a peer connection
  RTC_HANDLE_SOCKET    // a WebSocket (signalling, leaderboard)
};

void rtc_handle_opened(int id, RtcHandleKind kind);
void rtc_handle_closed(int id);

#endif /* NET_RTC_HANDLES_H */
