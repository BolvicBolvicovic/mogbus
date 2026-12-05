/**
 * @file
 * @brief Windows os_wait(): WSAPoll over sockets; with COM ports in the table,
 *        WaitForMultipleObjects over their overlapped I/O events and a WSAEventSelect event.
 */
#include "os/os_wait.h"
#include "os/os_time.h"
#include "os/os_win32.h"
#include <winsock2.h>
#include <windows.h>
#include <stddef.h>

_Static_assert(sizeof(os_wait_entry_t) == sizeof(WSAPOLLFD) &&
	       offsetof(os_wait_entry_t, events) == offsetof(WSAPOLLFD, events) &&
	       offsetof(os_wait_entry_t, revents) == offsetof(WSAPOLLFD, revents),
	       "os_wait_entry_t must match WSAPOLLFD");
_Static_assert(OS_WAIT_IN == POLLRDNORM &&
	       OS_WAIT_OUT == POLLWRNORM &&
	       OS_WAIT_ERR == POLLERR &&
	       OS_WAIT_HUP == POLLHUP &&
	       OS_WAIT_INVAL == POLLNVAL,
	       "OS_WAIT_* must be the WSAPoll bits");

/** @brief Longest single wait, so a stop request is seen quickly. */
enum
{
	WAIT_SLICE_MS = 50,
};

/**
 * @brief Makes WSAPoll's revents of one socket entry read like poll()'s; returns true when the
 *        entry is ready.
 */
static inline bool
socket_revents(os_wait_entry_t* e)
{
	/* WSAPoll reports INVALID_SOCKET entries as POLLNVAL; poll() ignores them. */
	if (e->fd == OS_SOCKET_INVALID)
		e->revents = 0;
	/* WSAPoll reports a peer's FIN (half-close) as POLLHUP; poll() reports POLLIN (read
	 * returns 0) and keeps POLLHUP for a fully closed connection. Servers rely on that to
	 * finish a pending response after a client's shutdown(SHUT_WR), also while they wait with
	 * no events. WSAPoll reports a reset as POLLHUP too, where poll() adds POLLERR, so a peek
	 * tells them apart: a FIN reads 0 bytes, a reset fails. */
	else if ((e->revents & POLLHUP) &&
		 !(e->revents & POLLERR))
	{
		char	byte;
		int	saved = WSAGetLastError();

		if (recv((SOCKET)e->fd, &byte, 1, MSG_PEEK) < 0 &&
		    WSAGetLastError() != WSAEWOULDBLOCK)
			e->revents |= POLLERR;
		else
			e->revents = (e->revents & ~POLLHUP) | (e->events & OS_WAIT_IN);
		WSASetLastError(saved);
	}
	return e->revents != 0;
}

/**
 * @brief One nonblocking pass over a table with COM ports: fills every revents and returns the
 *        number of ready entries (-1 on a WSAPoll failure).
 *
 * The COM ports' event handles to wait on are appended to handles (up to max) and wait_ms is
 * lowered for a port that must be polled (see os_win32_serial_poll()). Sockets are
 * polled in place, one WSAPoll per run of sockets between COM port entries.
 */
static int
poll_mixed(os_wait_entry_t* entries, u32 count, HANDLE* handles, u32* handle_count, u32 max,
	   int* wait_ms)
{
	int	rc = 0;
	u32	i  = 0;

	while (i < count)
	{
		u32	run = i;
		bool	any = false;

		if (os_win32_serial_entry(entries[i].fd))
		{
			void*	wait[2];
			u32	n = 0;

			entries[i].revents = os_win32_serial_poll(entries[i].fd, entries[i].events,
								  wait, &n, wait_ms);
			if (entries[i].revents)
				rc++;
			for (u32 k = 0; k < n && *handle_count < max; k++)
				handles[(*handle_count)++] = wait[k];
			i++;
			continue;
		}
		while (run < count &&
		       !os_win32_serial_entry(entries[run].fd))
		{
			any |= entries[run].fd != OS_SOCKET_INVALID;
			run++;
		}
		if (any &&
		    WSAPoll((WSAPOLLFD*)entries + i, run - i, 0) < 0)
			return -1;
		for (; i < run; i++)
		{
			if (!any)
				entries[i].revents = 0;
			else if (socket_revents(&entries[i]))
				rc++;
		}
	}
	return rc;
}

/**
 * @brief os_wait() slice for a table with COM ports: WaitForMultipleObjects on the ports' I/O
 *        events plus one WSAEventSelect event shared by every socket.
 */
static int
wait_mixed(os_wait_entry_t* entries, u32 count, int slice)
{
	HANDLE		handles[MAXIMUM_WAIT_OBJECTS];
	u32		handle_count = 0;
	WSAEVENT	net          = WSA_INVALID_EVENT;
	int		rc;

	/* The last slot is kept for the sockets' event. */
	rc = poll_mixed(entries, count, handles, &handle_count, MAXIMUM_WAIT_OBJECTS - 1, &slice);
	if (rc != 0 ||
	    slice == 0)
		return rc;
	for (u32 i = 0; i < count; i++)
	{
		long mask = FD_CLOSE;

		if (entries[i].fd == OS_SOCKET_INVALID ||
		    os_win32_serial_entry(entries[i].fd))
			continue;
		if (net == WSA_INVALID_EVENT)
		{
			net = WSACreateEvent();
			if (net == WSA_INVALID_EVENT)
				break;
			handles[handle_count++] = net;
		}
		if (entries[i].events & OS_WAIT_IN)
			mask |= FD_READ | FD_ACCEPT;
		if (entries[i].events & OS_WAIT_OUT)
			mask |= FD_WRITE | FD_CONNECT;
		/* Records an event that already holds, so nothing that happened since the poll is
		 * lost; a socket it refuses is still seen by the next slice. */
		WSAEventSelect(entries[i].fd, net, mask);
	}
	if (handle_count == 0)
		Sleep((DWORD)slice);
	else if (WaitForMultipleObjects(handle_count, handles, FALSE, (DWORD)slice) == WAIT_FAILED)
		rc = -1;
	if (net != WSA_INVALID_EVENT)
	{
		/* Sockets stay nonblocking after WSAEventSelect, which every caller's socket is. */
		for (u32 i = 0; i < count; i++)
		{
			if (entries[i].fd != OS_SOCKET_INVALID &&
			    !os_win32_serial_entry(entries[i].fd))
				WSAEventSelect(entries[i].fd, NULL, 0);
		}
		WSACloseEvent(net);
	}
	if (rc < 0)
		return -1;
	handle_count = 0;
	return poll_mixed(entries, count, handles, &handle_count, 0, &slice);
}

bool
os_wait_watchable(os_socket_t fd)
{
	return !os_win32_serial_entry(fd);
}

int
os_wait(os_wait_entry_t* entries, u32 count, int timeout_ms)
{
	int	rc       = 0;
	bool	serial   = false;
	/* GetTickCount() moves in ~16 ms steps, too coarse for an RTU frame gap. */
	u64	deadline = os_now_us() + (u64)(timeout_ms > 0 ? timeout_ms : 0) * 1000;

	for (u32 i = 0; i < count; i++)
		serial |= os_win32_serial_entry(entries[i].fd);
	for (;;)
	{
		int slice = WAIT_SLICE_MS;

		if (InterlockedExchange(&os_win32_interrupt, 0))
		{
			WSASetLastError(WSAEINTR);
			return -1;
		}
		if (timeout_ms >= 0)
		{
			u64 now  = os_now_us();
			int left = now >= deadline ? 0 : (int)((deadline - now + 999) / 1000);

			if (left < slice)
				slice = left;
		}
		if (serial)
		{
			rc = wait_mixed(entries, count, slice);
			if (rc < 0)
				return -1;
		}
		else
		{
			/* WSAPoll rejects an empty table: sleep out the slice instead. */
			if (count == 0)
				Sleep((DWORD)slice);
			else if (WSAPoll((WSAPOLLFD*)entries, count, slice) < 0)
				return -1;
			rc = 0;
			for (u32 i = 0; i < count; i++)
			{
				if (socket_revents(&entries[i]))
					rc++;
			}
		}
		if (rc > 0 ||
		    (timeout_ms >= 0 && os_now_us() >= deadline))
			return rc;
	}
}
