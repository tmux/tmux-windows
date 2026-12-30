/*
 * Copyright (c) 2026 Aditya Merchant <adityamerchant08@gmail.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * tmux-keep: start a tmux server that is still there after signing out of
 * Windows. See README.md in this directory for how it is used.
 *
 * Windows ends every program of a desktop session (the number "query user"
 * shows) when its user signs out. Only session 0, where services live, stays.
 * So a small service starts the server there, with the access token of
 * whoever asked: the very token their desktop runs with, which for an
 * administrator is the limited one. Signing the user in again (as Task
 * Scheduler does) needs their password or gives an administrator's shells
 * full rights without a prompt.
 *
 * The service runs as SYSTEM and takes requests from other programs, so:
 *
 * - it never starts anything with its own token, and opens nothing that a
 *   request names except while impersonating whoever sent it;
 * - the token is that of the other end of the pipe, never "the user at the
 *   screen", which would lend a sandboxed program the whole user;
 * - callers that are elevated, sandboxed, remote or not on a desktop are
 *   refused;
 * - it runs from Program Files, where only administrators can write, only
 *   while a server it started is running, and with no more privileges than
 *   it needs.
 *
 * The caller could start the same program with the same rights itself. What
 * it gains is that the program runs in session 0 and stays.
 */

#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <userenv.h>

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define __unused __attribute__((__unused__))

#define KEEP_NAME	L"tmux-keep"
/* Windows lets only administrators and services make a pipe of such a name. */
#define KEEP_PIPE	L"\\\\.\\pipe\\ProtectedPrefix\\Administrators\\tmux-keep"
#define KEEP_MAGIC	0x314b4d54	/* TMK1 */

/* No request is longer: Windows allows 32767 characters for each string. */
#define KEEP_MAX_MESSAGE (512 * 1024)
#define KEEP_MAX_STRING	32767

/* How many servers at a time, for one user and in all. */
#define KEEP_MAX_USER	16
#define KEEP_MAX_ALL	256

/* How long a caller may take to send a request, and an idle service stays. */
#define KEEP_CALLER_MS	5000
#define KEEP_IDLE_MS	15000

/*
 * A request is this and then the four strings, each with its final null and
 * the last with two. Lengths are in characters and count the nulls.
 */
struct keep_request {
	DWORD	magic;
	DWORD	program;	/* full path of tmux.exe */
	DWORD	line;		/* its command line */
	DWORD	directory;
	DWORD	environment;
};

enum keep_result {
	KEEP_OK,
	KEEP_BAD_REQUEST,
	KEEP_ELEVATED,
	KEEP_NOT_DESKTOP,
	KEEP_SANDBOXED,
	KEEP_TOO_MANY,
	KEEP_NOT_STARTED
};

struct keep_reply {
	DWORD	magic;
	DWORD	result;
	DWORD	error;		/* Windows' error code or 0 */
};

/* One server that was started, until the last of its processes is gone. */
struct keep_server {
	HANDLE			 job;
	HANDLE			 token;
	HANDLE			 profile;
	BYTE			 sid[SECURITY_MAX_SID_SIZE];
	struct keep_server	*next;
};

static struct keep_server	*keep_servers;
static HANDLE			 keep_stop;
static SERVICE_STATUS_HANDLE	 keep_status_handle;

/*
 * The service.
 */

static void
keep_status(DWORD state, DWORD error)
{
	SERVICE_STATUS	ss;

	memset(&ss, 0, sizeof ss);
	ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
	ss.dwCurrentState = state;
	ss.dwWin32ExitCode = error;
	if (state == SERVICE_RUNNING)
		ss.dwControlsAccepted = SERVICE_ACCEPT_STOP;
	else if (state != SERVICE_STOPPED)
		ss.dwWaitHint = 10000;
	SetServiceStatus(keep_status_handle, &ss);
}

static DWORD WINAPI
keep_control(DWORD control, __unused DWORD type, __unused void *data,
    __unused void *context)
{
	switch (control) {
	case SERVICE_CONTROL_STOP:
		keep_status(SERVICE_STOP_PENDING, 0);
		SetEvent(keep_stop);
		return (NO_ERROR);
	case SERVICE_CONTROL_INTERROGATE:
		return (NO_ERROR);
	}
	return (ERROR_CALL_NOT_IMPLEMENTED);
}

/*
 * Switch on a privilege this process has. The service is given only those it
 * asks for (keep_privileges), and Windows leaves most of them off.
 */
static const WCHAR keep_privileges[] =
    L"SeTcbPrivilege\0"			/* another session for a token */
    L"SeAssignPrimaryTokenPrivilege\0"	/* CreateProcessAsUser */
    L"SeIncreaseQuotaPrivilege\0"	/* CreateProcessAsUser */
    L"SeImpersonatePrivilege\0"		/* the caller's token */
    L"SeBackupPrivilege\0"		/* LoadUserProfile */
    L"SeRestorePrivilege\0";		/* LoadUserProfile */

static int
keep_enable_privileges(void)
{
	TOKEN_PRIVILEGES	 tp;
	const WCHAR		*name;
	HANDLE			 token;
	int			 ok = 1;

	if (!OpenProcessToken(GetCurrentProcess(),
	    TOKEN_ADJUST_PRIVILEGES|TOKEN_QUERY, &token))
		return (0);
	for (name = keep_privileges; *name != L'\0'; name += wcslen(name) + 1) {
		tp.PrivilegeCount = 1;
		tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		if (!LookupPrivilegeValueW(NULL, name,
		    &tp.Privileges[0].Luid) ||
		    !AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL) ||
		    GetLastError() != ERROR_SUCCESS)
			ok = 0;
	}
	CloseHandle(token);
	return (ok);
}

/* The integrity level of a token, or 0 if it cannot be read. */
static DWORD
keep_integrity(HANDLE token)
{
	union {
		TOKEN_MANDATORY_LABEL	label;
		BYTE			space[sizeof(TOKEN_MANDATORY_LABEL) +
					    SECURITY_MAX_SID_SIZE];
	} u;
	DWORD	size;
	PSID	sid;

	if (!GetTokenInformation(token, TokenIntegrityLevel, &u, sizeof u,
	    &size))
		return (0);
	sid = u.label.Label.Sid;
	return (*GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1));
}

/*
 * May whoever has this token have a server? Whatever cannot be read is a no.
 */
static enum keep_result
keep_check_token(HANDLE token)
{
	TOKEN_ELEVATION	elevation;
	DWORD		size, value, level;

	if (!GetTokenInformation(token, TokenElevation, &elevation,
	    sizeof elevation, &size) || elevation.TokenIsElevated)
		return (KEEP_ELEVATED);

	/* An AppContainer, a restricted token or a low label: a sandbox. */
	if (!GetTokenInformation(token, TokenIsAppContainer, &value,
	    sizeof value, &size) || value != 0 || IsTokenRestricted(token))
		return (KEEP_SANDBOXED);
	level = keep_integrity(token);
	if (level < SECURITY_MANDATORY_MEDIUM_RID)
		return (KEEP_SANDBOXED);
	if (level != SECURITY_MANDATORY_MEDIUM_RID)
		return (KEEP_ELEVATED);

	/* Session 0 is a service, a task or ssh, which stay anyway. */
	if (!GetTokenInformation(token, TokenSessionId, &value, sizeof value,
	    &size) || value == 0)
		return (KEEP_NOT_DESKTOP);
	return (KEEP_OK);
}

/*
 * The strings of a request. Each has to be exactly as long as it says and
 * together they are the whole message.
 */
static int
keep_parse(BYTE *message, DWORD size, WCHAR **strings)
{
	struct keep_request	 rq;
	DWORD			 length[4], left, i, j;
	WCHAR			*s;

	if (size < sizeof rq)
		return (0);
	memcpy(&rq, message, sizeof rq);
	if (rq.magic != KEEP_MAGIC || (size - sizeof rq) % sizeof *s != 0)
		return (0);
	length[0] = rq.program;
	length[1] = rq.line;
	length[2] = rq.directory;
	length[3] = rq.environment;

	s = (WCHAR *)(message + sizeof rq);
	left = (size - sizeof rq) / sizeof *s;
	for (i = 0; i < 4; i++) {
		if (length[i] < 2 || length[i] > left ||
		    (i < 3 && length[i] > KEEP_MAX_STRING))
			return (0);
		if (s[length[i] - 1] != L'\0')
			return (0);
		for (j = 0; i < 3 && j < length[i] - 1; j++) {
			if (s[j] == L'\0')
				return (0);
		}
		strings[i] = s;
		s += length[i];
		left -= length[i];
	}
	if (left != 0 || s[-2] != L'\0')
		return (0);

	/* Full paths on a drive, not a device or another computer's share. */
	for (i = 0; i < 3; i += 2) {
		s = strings[i];
		if (!((s[0] >= L'A' && s[0] <= L'Z') ||
		    (s[0] >= L'a' && s[0] <= L'z')) || s[1] != L':' ||
		    (s[2] != L'\\' && s[2] != L'/'))
			return (0);
	}
	return (1);
}

static void
keep_free_server(struct keep_server *ks)
{
	if (ks->profile != NULL)
		UnloadUserProfile(ks->token, ks->profile);
	if (ks->job != NULL)
		CloseHandle(ks->job);
	if (ks->token != NULL)
		CloseHandle(ks->token);
	free(ks);
}

/*
 * Start what was asked for with the caller's token, in session 0. On failure
 * nothing of it is left.
 */
static DWORD
keep_start_server(HANDLE caller, WCHAR **strings, PSID sid)
{
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit;
	struct keep_server	*ks;
	STARTUPINFOEXW		 si;
	PROCESS_INFORMATION	 pi;
	PROFILEINFOW		 profile;
	void			*list[16];	/* room for one attribute */
	SIZE_T			 size = sizeof list;
	WCHAR			 user[257], domain[257], empty[] = L"";
	DWORD			 session = 0, user_size = 257;
	DWORD			 domain_size = 257, error;
	SID_NAME_USE		 use;
	BOOL			 ok;

	if ((ks = calloc(1, sizeof *ks)) == NULL)
		return (ERROR_NOT_ENOUGH_MEMORY);
	if (!CopySid(sizeof ks->sid, ks->sid, sid) ||
	    !DuplicateTokenEx(caller, MAXIMUM_ALLOWED, NULL,
	    SecurityImpersonation, TokenPrimary, &ks->token) ||
	    !SetTokenInformation(ks->token, TokenSessionId, &session,
	    sizeof session))
		goto fail;

	/*
	 * Everything the server starts is in the job, which is how we know
	 * when the last of it has gone. It ends with the job, and the job with
	 * this process, however that ends.
	 */
	memset(&limit, 0, sizeof limit);
	limit.BasicLimitInformation.LimitFlags =
	    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if ((ks->job = CreateJobObjectW(NULL, NULL)) == NULL ||
	    !SetInformationJobObject(ks->job,
	    JobObjectExtendedLimitInformation, &limit, sizeof limit))
		goto fail;

	/*
	 * Why: at sign-out Windows closes the user's part of the registry
	 * (HKEY_CURRENT_USER) unless somebody holds it, and programs left
	 * running would find it gone.
	 */
	if (!LookupAccountSidW(NULL, sid, user, &user_size, domain,
	    &domain_size, &use))
		goto fail;
	memset(&profile, 0, sizeof profile);
	profile.dwSize = sizeof profile;
	profile.dwFlags = PI_NOUI;
	profile.lpUserName = user;
	if (!LoadUserProfileW(ks->token, &profile))
		goto fail;
	ks->profile = profile.hProfile;

	/*
	 * Why a list: put into the job after it was made, the process could be
	 * used by the caller, whose it is, before it is in there.
	 */
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.lpDesktop = empty;
	si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)list;
	if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0,
	    &size) || !UpdateProcThreadAttribute(si.lpAttributeList, 0,
	    PROC_THREAD_ATTRIBUTE_JOB_LIST, &ks->job, sizeof ks->job, NULL,
	    NULL))
		goto fail;

	/*
	 * Why impersonate: otherwise the program's file and the directory are
	 * opened as SYSTEM, which can reach files the caller cannot.
	 */
	if (!ImpersonateLoggedOnUser(caller))
		goto fail;
	ok = CreateProcessAsUserW(ks->token, strings[0], strings[1], NULL,
	    NULL, FALSE, CREATE_NO_WINDOW|CREATE_UNICODE_ENVIRONMENT|
	    EXTENDED_STARTUPINFO_PRESENT, strings[3], strings[2],
	    &si.StartupInfo, &pi);
	error = GetLastError();
	if (!RevertToSelf())
		ExitProcess(1);
	if (!ok) {
		SetLastError(error);
		goto fail;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	ks->next = keep_servers;
	keep_servers = ks;
	return (ERROR_SUCCESS);

fail:
	error = GetLastError();
	keep_free_server(ks);
	return (error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE);
}

/* Read or write one message, giving up at the time limit or on a stop. */
static int
keep_transfer(HANDLE pipe, HANDLE event, void *data, DWORD *size, int writing)
{
	OVERLAPPED	o;
	HANDLE		wait[2] = { event, keep_stop };
	BOOL		ok;

	memset(&o, 0, sizeof o);
	o.hEvent = event;
	if (writing)
		ok = WriteFile(pipe, data, *size, NULL, &o);
	else
		ok = ReadFile(pipe, data, *size, NULL, &o);
	if (!ok && GetLastError() != ERROR_IO_PENDING)
		return (0);
	if (WaitForMultipleObjects(2, wait, FALSE, KEEP_CALLER_MS) !=
	    WAIT_OBJECT_0)
		CancelIoEx(pipe, &o);
	/* The buffer is Windows' until this returns, cancelled or not. */
	return (GetOverlappedResult(pipe, &o, size, TRUE) != 0);
}

/* Answer one caller. */
static void
keep_serve(HANDLE pipe, HANDLE event, BYTE *message)
{
	struct keep_reply	 reply = { KEEP_MAGIC, KEEP_BAD_REQUEST, 0 };
	struct keep_server	*ks;
	union {
		TOKEN_USER	 user;
		BYTE		 space[sizeof(TOKEN_USER) +
				     SECURITY_MAX_SID_SIZE];
	} u;
	WCHAR			*strings[4];
	HANDLE			 token = NULL;
	DWORD			 size = KEEP_MAX_MESSAGE, n, all = 0, mine = 0;
	BOOL			 ok;

	if (!keep_transfer(pipe, event, message, &size, 0))
		return;

	/* Whose message was it? Only after reading does Windows say. */
	if (!ImpersonateNamedPipeClient(pipe))
		return;
	ok = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY|TOKEN_DUPLICATE|
	    TOKEN_IMPERSONATE, TRUE, &token);
	if (!RevertToSelf())
		ExitProcess(1);
	if (!ok)
		return;

	reply.result = keep_check_token(token);
	if (reply.result != KEEP_OK)
		goto out;
	if (!keep_parse(message, size, strings)) {
		reply.result = KEEP_BAD_REQUEST;
		goto out;
	}
	if (!GetTokenInformation(token, TokenUser, &u, sizeof u, &n)) {
		reply.result = KEEP_NOT_STARTED;
		reply.error = GetLastError();
		goto out;
	}
	for (ks = keep_servers; ks != NULL; ks = ks->next) {
		all++;
		if (EqualSid(ks->sid, u.user.User.Sid))
			mine++;
	}
	if (all >= KEEP_MAX_ALL || mine >= KEEP_MAX_USER) {
		reply.result = KEEP_TOO_MANY;
		goto out;
	}
	reply.error = keep_start_server(token, strings, u.user.User.Sid);
	if (reply.error != ERROR_SUCCESS)
		reply.result = KEEP_NOT_STARTED;

out:
	CloseHandle(token);
	size = sizeof reply;
	if (keep_transfer(pipe, event, &reply, &size, 1)) {
		/* Leave the caller time to read it: it closes its end. */
		size = sizeof reply;
		keep_transfer(pipe, event, message, &size, 0);
	}
}

/* Forget the servers that have gone, or end them all. */
static void
keep_sweep(int end)
{
	JOBOBJECT_BASIC_ACCOUNTING_INFORMATION	  info;
	struct keep_server			**p = &keep_servers, *ks;

	while ((ks = *p) != NULL) {
		if (end)
			TerminateJobObject(ks->job, 1);
		else if (!QueryInformationJobObject(ks->job,
		    JobObjectBasicAccountingInformation, &info, sizeof info,
		    NULL) || info.ActiveProcesses != 0) {
			p = &ks->next;
			continue;
		}
		*p = ks->next;
		keep_free_server(ks);
	}
}

static DWORD
keep_run(void)
{
	SECURITY_ATTRIBUTES	 sa = { sizeof sa, NULL, FALSE };
	OVERLAPPED		 o;
	HANDLE			 pipe, event, wait[2];
	BYTE			*message;
	ULONGLONG		 last;
	DWORD			 error, n;
	int			 connected;

	/*
	 * Only somebody signed in at a desktop, not over the network, and
	 * nothing below the medium label. An AppContainer would need an entry
	 * of its own.
	 */
	if (!keep_enable_privileges() ||
	    !ConvertStringSecurityDescriptorToSecurityDescriptorW(
	    L"D:P(D;;GA;;;NU)(A;;GA;;;SY)(A;;0x12019b;;;IU)S:(ML;;NWNR;;;ME)",
	    SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL) ||
	    (message = malloc(KEEP_MAX_MESSAGE)) == NULL ||
	    (event = CreateEventW(NULL, TRUE, FALSE, NULL)) == NULL)
		return (GetLastError());

	/*
	 * FIRST_PIPE_INSTANCE: if another program has a pipe of this name
	 * already, do not share it.
	 */
	pipe = CreateNamedPipeW(KEEP_PIPE, PIPE_ACCESS_DUPLEX|
	    FILE_FLAG_OVERLAPPED|FILE_FLAG_FIRST_PIPE_INSTANCE,
	    PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|
	    PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, &sa);
	if (pipe == INVALID_HANDLE_VALUE)
		return (GetLastError());
	LocalFree(sa.lpSecurityDescriptor);
	keep_status(SERVICE_RUNNING, 0);

	wait[0] = keep_stop;
	wait[1] = event;
	last = GetTickCount64();
	for (;;) {
		/* One caller at a time. */
		memset(&o, 0, sizeof o);
		o.hEvent = event;
		ResetEvent(event);
		connected = 0;
		if (!ConnectNamedPipe(pipe, &o)) {
			error = GetLastError();
			if (error == ERROR_PIPE_CONNECTED)
				connected = 1;
			else if (error == ERROR_NO_DATA) {
				/* It came and went. */
				DisconnectNamedPipe(pipe);
				continue;
			} else if (error != ERROR_IO_PENDING)
				return (error);
		}
		while (!connected) {
			n = WaitForMultipleObjects(2, wait, FALSE, 2000);
			keep_sweep(0);
			if (n == WAIT_OBJECT_0 + 1) {
				connected = GetOverlappedResult(pipe, &o, &n,
				    FALSE);
				break;
			}
			if (keep_servers != NULL)
				last = GetTickCount64();
			if (n == WAIT_TIMEOUT &&
			    GetTickCount64() - last < KEEP_IDLE_MS)
				continue;
			/* Told to stop, or nothing left to do. */
			keep_status(SERVICE_STOP_PENDING, 0);
			keep_sweep(1);
			return (ERROR_SUCCESS);
		}
		if (connected)
			keep_serve(pipe, event, message);
		DisconnectNamedPipe(pipe);
		last = GetTickCount64();
	}
}

static void WINAPI
keep_service_main(__unused DWORD argc, __unused LPWSTR *argv)
{
	DWORD	error;

	if ((keep_stop = CreateEventW(NULL, TRUE, FALSE, NULL)) == NULL)
		return;
	keep_status_handle = RegisterServiceCtrlHandlerExW(KEEP_NAME,
	    keep_control, NULL);
	if (keep_status_handle == NULL)
		return;
	keep_status(SERVICE_START_PENDING, 0);
	error = keep_run();
	keep_status(SERVICE_STOPPED, error);
}

/*
 * install and remove.
 */

/* The folder and the program that the service runs. */
static int
keep_paths(WCHAR *directory, WCHAR *program)
{
	PWSTR	files;

	if (SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &files) !=
	    S_OK)
		return (0);
	_snwprintf(directory, MAX_PATH, L"%ls\\tmux-keep", files);
	_snwprintf(program, MAX_PATH, L"%ls\\tmux-keep\\tmux-keep.exe", files);
	CoTaskMemFree(files);
	directory[MAX_PATH - 1] = program[MAX_PATH - 1] = L'\0';
	return (1);
}

/* Who may start the service: nobody (SERVICE_DISABLED) or everybody. */
static int
keep_allow_start(SC_HANDLE service, DWORD type)
{
	return (ChangeServiceConfigW(service, SERVICE_NO_CHANGE, type,
	    SERVICE_NO_CHANGE, NULL, NULL, NULL, NULL, NULL, NULL, NULL));
}

/*
 * Stop the service if it is running. It runs while there are servers that it
 * started, and stopping it ends them, so that needs to be asked for. It is
 * left disabled, or any user could start it again before it is replaced.
 */
static DWORD
keep_stop_service(SC_HANDLE service, int force)
{
	SERVICE_STATUS	ss;
	int		i;

	if (!keep_allow_start(service, SERVICE_DISABLED) ||
	    !QueryServiceStatus(service, &ss))
		return (GetLastError());
	if (ss.dwCurrentState == SERVICE_STOPPED)
		return (ERROR_SUCCESS);
	if (!force)
		return (ERROR_SERVICE_ALREADY_RUNNING);
	for (i = 0; i < 100; i++) {
		/* Again each time: one that is still starting refuses it. */
		ControlService(service, SERVICE_CONTROL_STOP, &ss);
		if (!QueryServiceStatus(service, &ss))
			return (GetLastError());
		if (ss.dwCurrentState == SERVICE_STOPPED) {
			/* The process needs a moment to go. */
			Sleep(500);
			return (ERROR_SUCCESS);
		}
		Sleep(100);
	}
	return (ERROR_SERVICE_REQUEST_TIMEOUT);
}

static DWORD
keep_install(int force)
{
	SERVICE_REQUIRED_PRIVILEGES_INFOW	 rp;
	SERVICE_DESCRIPTIONW			 sd;
	PSECURITY_DESCRIPTOR			 acl = NULL;
	SC_HANDLE				 manager, service;
	WCHAR					 directory[MAX_PATH];
	WCHAR					 program[MAX_PATH];
	WCHAR					 self[MAX_PATH];
	WCHAR					 line[MAX_PATH + 16];
	DWORD					 error, n;

	n = GetModuleFileNameW(NULL, self, MAX_PATH);
	if (n == 0 || n == MAX_PATH || !keep_paths(directory, program))
		return (ERROR_BAD_PATHNAME);
	manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
	if (manager == NULL)
		return (GetLastError());
	service = OpenServiceW(manager, KEEP_NAME, SERVICE_ALL_ACCESS);
	if (service != NULL && (error = keep_stop_service(service, force)) != 0)
		goto out;

	/* Program Files gives what is made in it its own rights. */
	if (!CreateDirectoryW(directory, NULL) &&
	    GetLastError() != ERROR_ALREADY_EXISTS) {
		error = GetLastError();
		goto out;
	}
	if (_wcsicmp(self, program) != 0 &&
	    !CopyFileW(self, program, FALSE)) {
		error = GetLastError();
		goto out;
	}

	if (service == NULL) {
		_snwprintf(line, MAX_PATH + 16, L"\"%ls\" service", program);
		service = CreateServiceW(manager, KEEP_NAME,
		    L"tmux: keep sessions after sign-out", SERVICE_ALL_ACCESS,
		    SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START,
		    SERVICE_ERROR_NORMAL, line, NULL, NULL, NULL, NULL, NULL);
		if (service == NULL) {
			error = GetLastError();
			goto out;
		}
	}
	sd.lpDescription = L"Starts tmux servers that stay when their user "
	    L"signs out. Runs only while there are any; stopping it ends them.";
	rp.pmszRequiredPrivileges = (WCHAR *)keep_privileges;

	/*
	 * Windows' usual list for a service, and whoever is signed in at a
	 * desktop may start it (RP) and see whether it runs (LC).
	 */
	if (!ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &sd) ||
	    !ChangeServiceConfig2W(service,
	    SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &rp) ||
	    !ConvertStringSecurityDescriptorToSecurityDescriptorW(
	    L"D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)"
	    L"(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWRPLOCRRC;;;IU)",
	    SDDL_REVISION_1, &acl, NULL) ||
	    !SetServiceObjectSecurity(service, DACL_SECURITY_INFORMATION, acl)) {
		error = GetLastError();
		DeleteService(service);
	} else
		error = ERROR_SUCCESS;
	LocalFree(acl);

out:
	if (service != NULL) {
		if (!keep_allow_start(service, SERVICE_DEMAND_START) &&
		    error == ERROR_SUCCESS)
			error = GetLastError();
		CloseServiceHandle(service);
	}
	CloseServiceHandle(manager);
	return (error);
}

static DWORD
keep_remove(int force)
{
	SC_HANDLE	manager, service;
	WCHAR		directory[MAX_PATH], program[MAX_PATH];
	WCHAR		old[MAX_PATH + 16];
	DWORD		error;

	if (!keep_paths(directory, program))
		return (ERROR_BAD_PATHNAME);
	manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
	if (manager == NULL)
		return (GetLastError());
	service = OpenServiceW(manager, KEEP_NAME, SERVICE_ALL_ACCESS);
	if (service == NULL) {
		error = GetLastError();
		CloseServiceHandle(manager);
		if (error != ERROR_SERVICE_DOES_NOT_EXIST)
			return (error);
	} else {
		error = keep_stop_service(service, force);
		if (error == ERROR_SUCCESS && !DeleteService(service))
			error = GetLastError();
		if (error != ERROR_SUCCESS)
			keep_allow_start(service, SERVICE_DEMAND_START);
		CloseServiceHandle(service);
		CloseServiceHandle(manager);
		if (error != ERROR_SUCCESS)
			return (error);
	}

	/*
	 * This may be the very program, which cannot go while it runs. Another
	 * name, or the restart would take one that is installed until then.
	 */
	if (!DeleteFileW(program) && GetLastError() == ERROR_ACCESS_DENIED) {
		_snwprintf(old, MAX_PATH + 16, L"%ls.%lu", program,
		    GetCurrentProcessId());
		MoveFileExW(program, old, 0);
		MoveFileExW(old, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
		MoveFileExW(directory, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
	} else
		RemoveDirectoryW(directory);
	return (ERROR_SUCCESS);
}

/*
 * What the user types.
 */

static void
keep_print_error(const WCHAR *what, DWORD error)
{
	WCHAR	text[512];
	DWORD	n;

	n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM|
	    FORMAT_MESSAGE_IGNORE_INSERTS, NULL, error, 0, text, 512, NULL);
	while (n > 0 && (text[n - 1] == L'\n' || text[n - 1] == L'\r'))
		text[--n] = L'\0';
	if (n == 0)
		_snwprintf(text, 512, L"error %lu", error);
	fwprintf(stderr, L"tmux-keep: %ls: %ls\n", what, text);
}

/* Why there is no server. */
static void
keep_print_result(DWORD result, DWORD error)
{
	switch (result) {
	case KEEP_ELEVATED:
		fwprintf(stderr, L"tmux-keep: not from an administrator's "
		    L"window. Run it from a normal one.\n");
		break;
	case KEEP_NOT_DESKTOP:
		fwprintf(stderr, L"tmux-keep: this is not a desktop session. "
		    L"A tmux started here, for example\nover SSH, does not "
		    L"end when somebody signs out: run tmux itself.\n");
		break;
	case KEEP_SANDBOXED:
		fwprintf(stderr, L"tmux-keep: not from a sandboxed program\n");
		break;
	case KEEP_TOO_MANY:
		fwprintf(stderr, L"tmux-keep: too many servers\n");
		break;
	case KEEP_NOT_STARTED:
		keep_print_error(L"tmux was not started", error);
		break;
	default:
		fwprintf(stderr, L"tmux-keep: the service is of another "
		    L"version. Run \"tmux-keep install\" again.\n");
		break;
	}
}

/* What the service will say to this process, or whether it is elevated. */
static enum keep_result
keep_check_self(void)
{
	enum keep_result	result;
	HANDLE			token;

	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return (KEEP_SANDBOXED);
	result = keep_check_token(token);
	CloseHandle(token);
	return (result);
}

/* Do an install or remove here, or in a copy that Windows asks about. */
static int
keep_administer(const WCHAR *what, int force)
{
	SHELLEXECUTEINFOW	se;
	WCHAR			self[MAX_PATH], arguments[32];
	DWORD			error;
	int			install = (wcscmp(what, L"install") == 0);

	if (keep_check_self() == KEEP_ELEVATED)
		error = install ? keep_install(force) : keep_remove(force);
	else {
		if (GetModuleFileNameW(NULL, self, MAX_PATH) == MAX_PATH) {
			keep_print_error(what, ERROR_BAD_PATHNAME);
			return (1);
		}
		_snwprintf(arguments, 32, L"%ls%ls", what, force ? L" -f" : L"");
		memset(&se, 0, sizeof se);
		se.cbSize = sizeof se;
		se.fMask = SEE_MASK_NOCLOSEPROCESS|SEE_MASK_NOASYNC;
		se.lpVerb = L"runas";
		se.lpFile = self;
		se.lpParameters = arguments;
		se.nShow = SW_HIDE;
		if (!ShellExecuteExW(&se)) {
			keep_print_error(what, GetLastError());
			return (1);
		}
		WaitForSingleObject(se.hProcess, INFINITE);
		if (!GetExitCodeProcess(se.hProcess, &error))
			error = GetLastError();
		CloseHandle(se.hProcess);
	}

	if (error == ERROR_SERVICE_ALREADY_RUNNING) {
		fwprintf(stderr, L"tmux-keep: there are tmux servers that it "
		    L"keeps running, perhaps another user's.\nEnd them with "
		    L"\"tmux kill-server\" and try again in 20 seconds, or "
		    L"end them all\nwith \"tmux-keep %ls -f\".\n", what);
	} else if (error != ERROR_SUCCESS)
		keep_print_error(what, error);
	else if (install) {
		wprintf(L"Installed. \"tmux-keep start\" starts a tmux that "
		    L"stays when you sign out.\n");
	} else
		wprintf(L"Removed.\n");
	/* The exit code tells the copy that asked. */
	return (error);
}

/* tmux.exe: beside this program, or else as a shell would find it. */
static int
keep_find_tmux(WCHAR *path)
{
	WCHAR	*slash;
	DWORD	 n;

	n = GetModuleFileNameW(NULL, path, MAX_PATH);
	if (n != 0 && n < MAX_PATH - 8 &&
	    (slash = wcsrchr(path, L'\\')) != NULL) {
		wcscpy(slash + 1, L"tmux.exe");
		if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
			return (1);
	}
	/* Why not NULL: that is the current directory first. */
	if (_wgetenv(L"PATH") == NULL)
		return (0);
	n = SearchPathW(_wgetenv(L"PATH"), L"tmux.exe", NULL, MAX_PATH, path,
	    NULL);
	return (n != 0 && n < MAX_PATH);
}

/*
 * Run tmux with a command and read the number it prints. Returns -1 if it
 * fails, which is what it does if there is no server.
 */
static int
keep_ask_tmux(const WCHAR *program, const WCHAR *options, const WCHAR *command)
{
	SECURITY_ATTRIBUTES	 sa = { sizeof sa, NULL, TRUE };
	STARTUPINFOW		 si;
	PROCESS_INFORMATION	 pi;
	HANDLE			 rd, wr, null;
	WCHAR			*line;
	size_t			 size;
	char			 out[32];
	DWORD			 code = 1, n = 0;
	BOOL			 ok;

	size = wcslen(program) + wcslen(options) + wcslen(command) + 8;
	if ((line = calloc(size, sizeof *line)) == NULL)
		return (-1);
	_snwprintf(line, size - 1, L"\"%ls\" %ls %ls", program, options,
	    command);
	null = CreateFileW(L"NUL", GENERIC_READ|GENERIC_WRITE,
	    FILE_SHARE_READ|FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
	if (null == INVALID_HANDLE_VALUE || !CreatePipe(&rd, &wr, &sa, 0)) {
		free(line);
		return (-1);
	}
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = null;
	si.hStdOutput = wr;
	si.hStdError = null;
	ok = CreateProcessW(program, line, NULL, NULL, TRUE, 0, NULL, NULL,
	    &si, &pi);
	CloseHandle(wr);
	CloseHandle(null);
	free(line);
	if (!ok) {
		CloseHandle(rd);
		return (-1);
	}
	if (!ReadFile(rd, out, sizeof out - 1, &n, NULL))
		n = 0;
	out[n] = '\0';
	CloseHandle(rd);
	WaitForSingleObject(pi.hProcess, INFINITE);
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return (code == 0 ? atoi(out) : -1);
}

/* Is a server there (1), and does it stay (2)? */
static int
keep_look(const WCHAR *program, const WCHAR *options)
{
	DWORD	session;
	int	pid;

	pid = keep_ask_tmux(program, options, L"display-message -p \"#{pid}\"");
	if (pid <= 0)
		return (0);
	if (ProcessIdToSessionId(pid, &session) && session == 0)
		return (2);
	return (1);
}

/*
 * The service's pipe, starting the service if need be, or NULL. That it is
 * the service's, and not that of a program waiting for our environment and
 * our token, is certain before anything is written.
 */
static HANDLE
keep_connect(DWORD *error)
{
	SERVICE_STATUS_PROCESS	 ss;
	SC_HANDLE		 manager, service;
	HANDLE			 pipe = NULL;
	ULONG			 pid;
	DWORD			 n, mode = PIPE_READMODE_MESSAGE;
	int			 i;

	if ((manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT)) == NULL) {
		*error = GetLastError();
		return (NULL);
	}
	service = OpenServiceW(manager, KEEP_NAME, SERVICE_START|
	    SERVICE_QUERY_STATUS);
	if (service == NULL) {
		*error = GetLastError();
		CloseServiceHandle(manager);
		return (NULL);
	}
	*error = ERROR_SERVICE_REQUEST_TIMEOUT;
	for (i = 0; i < 100; i++) {
		/* It may be starting, or on its way out. */
		if (!StartServiceW(service, 0, NULL) &&
		    GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
			*error = GetLastError();
			if (*error == ERROR_ACCESS_DENIED ||
			    *error == ERROR_SERVICE_DISABLED ||
			    *error == ERROR_FILE_NOT_FOUND)
				break;
		}
		pipe = CreateFileW(KEEP_PIPE, GENERIC_READ|GENERIC_WRITE, 0,
		    NULL, OPEN_EXISTING, SECURITY_SQOS_PRESENT|
		    SECURITY_IMPERSONATION, NULL);
		if (pipe != INVALID_HANDLE_VALUE) {
			if (QueryServiceStatusEx(service,
			    SC_STATUS_PROCESS_INFO, (BYTE *)&ss, sizeof ss,
			    &n) && GetNamedPipeServerProcessId(pipe, &pid) &&
			    ss.dwProcessId != 0 && pid == ss.dwProcessId &&
			    SetNamedPipeHandleState(pipe, &mode, NULL, NULL))
				break;
			CloseHandle(pipe);
			*error = ERROR_ACCESS_DENIED;
		} else if (GetLastError() == ERROR_ACCESS_DENIED)
			*error = ERROR_ACCESS_DENIED;
		pipe = NULL;
		Sleep(100);
	}
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return (pipe);
}

/* Ask the service to run this command line of tmux. */
static int
keep_request(const WCHAR *program, const WCHAR *line)
{
	struct keep_request	 rq;
	struct keep_reply	 reply;
	const WCHAR		*strings[4];
	WCHAR			 directory[KEEP_MAX_STRING], *environment, *s;
	BYTE			*message;
	HANDLE			 pipe;
	DWORD			 length[4], size, error, i;
	int			 ok;

	size = GetCurrentDirectoryW(KEEP_MAX_STRING, directory);
	if (size == 0 || size >= KEEP_MAX_STRING || directory[1] != L':' ||
	    program[1] != L':') {
		fwprintf(stderr, L"tmux-keep: the current directory and "
		    L"tmux.exe must be on a drive, not \\\\...\n");
		return (0);
	}
	if ((environment = GetEnvironmentStringsW()) == NULL)
		return (0);
	for (s = environment; *s != L'\0'; s += wcslen(s) + 1)
		;
	strings[0] = program;
	strings[1] = line;
	strings[2] = directory;
	strings[3] = environment;
	for (i = 0, size = sizeof rq; i < 4; i++) {
		length[i] = (i == 3) ? s - environment + 1 :
		    wcslen(strings[i]) + 1;
		size += length[i] * sizeof *s;
	}
	if (size > KEEP_MAX_MESSAGE || (message = malloc(size)) == NULL) {
		fwprintf(stderr, L"tmux-keep: the environment is too big\n");
		return (0);
	}
	rq.magic = KEEP_MAGIC;
	rq.program = length[0];
	rq.line = length[1];
	rq.directory = length[2];
	rq.environment = length[3];
	memcpy(message, &rq, sizeof rq);
	for (i = 0, s = (WCHAR *)(message + sizeof rq); i < 4; i++) {
		memcpy(s, strings[i], length[i] * sizeof *s);
		s += length[i];
	}
	FreeEnvironmentStringsW(environment);

	if ((pipe = keep_connect(&error)) == NULL) {
		free(message);
		if (error == ERROR_SERVICE_DOES_NOT_EXIST) {
			fwprintf(stderr, L"tmux-keep: not installed. Run "
			    L"\"tmux-keep install\" first; it asks for an "
			    L"administrator.\n");
		} else
			keep_print_error(L"cannot reach the service", error);
		return (0);
	}
	memset(&reply, 0, sizeof reply);
	ok = WriteFile(pipe, message, size, &i, NULL) &&
	    ReadFile(pipe, &reply, sizeof reply, &i, NULL) &&
	    i == sizeof reply && reply.magic == KEEP_MAGIC;
	error = GetLastError();
	CloseHandle(pipe);
	free(message);
	if (!ok) {
		keep_print_error(L"no answer from the service", error);
		return (0);
	}
	if (reply.result == KEEP_OK)
		return (1);
	keep_print_result(reply.result, reply.error);
	return (0);
}

/* Which server (tmux's -f, -L and -S), as it was typed, quotes and all. */
static const WCHAR *
keep_options(void)
{
	const WCHAR	*s = GetCommandLineW();

	/* The program's name, then "start". */
	if (*s == L'"') {
		for (s++; *s != L'\0' && *s != L'"'; s++)
			;
		if (*s != L'\0')
			s++;
	} else
		s += wcscspn(s, L" \t");
	s += wcsspn(s, L" \t");
	s += wcscspn(s, L" \t");
	return (s + wcsspn(s, L" \t"));
}

/*
 * Remote Desktop can give each session a folder of its own for %TEMP%, named
 * after the session's number, and delete it at sign-out. tmux's socket would
 * be gone with it and the server out of reach.
 */
static int
keep_socket_goes(int argc, wchar_t **argv, DWORD session)
{
	const WCHAR	*temp = _wgetenv(L"TEMP");
	WCHAR		 number[16];
	size_t		 n;
	int		 i;

	for (i = 2; i < argc; i++) {
		if (argv[i][1] == L'S')
			return (0);
		if (argv[i][2] == L'\0')
			i++;
	}
	if (_wgetenv(L"TMUX_TMPDIR") != NULL || temp == NULL)
		return (0);
	n = wcslen(temp);
	while (n > 0 && (temp[n - 1] == L'\\' || temp[n - 1] == L'/'))
		n--;
	_snwprintf(number, 16, L"\\%lu", session);
	return (n > wcslen(number) && wcsncmp(temp + n - wcslen(number),
	    number, wcslen(number)) == 0);
}

/* The size and date of a file, not of a link to it: winget makes links. */
static int
keep_file_info(const WCHAR *path, BY_HANDLE_FILE_INFORMATION *info)
{
	HANDLE	file;
	BOOL	ok;

	file = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ|
	    FILE_SHARE_WRITE|FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return (0);
	ok = GetFileInformationByHandle(file, info);
	CloseHandle(file);
	return (ok);
}

/* A package manager updates this program, but not the service's copy. */
static void
keep_compare(void)
{
	BY_HANDLE_FILE_INFORMATION	a, b;
	WCHAR				self[MAX_PATH], directory[MAX_PATH];
	WCHAR				program[MAX_PATH];
	DWORD				n;

	n = GetModuleFileNameW(NULL, self, MAX_PATH);
	if (n != 0 && n < MAX_PATH && keep_paths(directory, program) &&
	    keep_file_info(self, &a) && keep_file_info(program, &b) &&
	    (a.nFileSizeLow != b.nFileSizeLow ||
	    CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) != 0)) {
		wprintf(L"The service is from another version of tmux-keep: "
		    L"\"tmux-keep install\" updates it.\n");
	}
}

static int
keep_start(int argc, wchar_t **argv)
{
	const WCHAR	*options = keep_options();
	enum keep_result result;
	WCHAR		 program[MAX_PATH], *line;
	DWORD		 session;
	size_t		 size;
	int		 i, there;

	/* Session 0 first: over SSH an administrator is elevated as well. */
	if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) ||
	    session == 0)
		result = KEEP_NOT_DESKTOP;
	else
		result = keep_check_self();
	if (result != KEEP_OK) {
		keep_print_result(result, 0);
		return (1);
	}
	if (keep_socket_goes(argc, argv, session)) {
		fwprintf(stderr, L"tmux-keep: this session's %%TEMP%% may be "
		    L"deleted when you sign out, and tmux's\nsocket with it. "
		    L"Set TMUX_TMPDIR to a folder that stays, for example with\n"
		    L"setx TMUX_TMPDIR \"%ls\"\nand run this again in a new "
		    L"window.\n", _wgetenv(L"LOCALAPPDATA"));
		return (1);
	}
	if (!keep_find_tmux(program)) {
		fwprintf(stderr, L"tmux-keep: no tmux.exe beside this program "
		    L"or on PATH\n");
		return (1);
	}
	switch (keep_look(program, options)) {
	case 1:
		fwprintf(stderr, L"tmux-keep: tmux is running already, and "
		    L"ends when you sign out. A running one\ncannot be moved: "
		    L"when you can do without its sessions, run \"tmux "
		    L"kill-server\"\nand then this again.\n");
		return (1);
	case 2:
		wprintf(L"tmux is running already and stays when you sign "
		    L"out.\n");
		return (0);
	}

	size = wcslen(program) + wcslen(options) + 32;
	if ((line = calloc(size, sizeof *line)) == NULL)
		return (1);
	_snwprintf(line, size - 1, L"\"%ls\" %ls new-session -d", program,
	    options);
	if (!keep_request(program, line))
		return (1);
	free(line);
	for (i = 0, there = 0; i < 100 && there == 0; i++) {
		Sleep(200);
		there = keep_look(program, options);
	}
	if (there != 2) {
		fwprintf(stderr, L"tmux-keep: tmux did not start. Does \"tmux "
		    L"new\" work?\n");
		return (1);
	}
	wprintf(L"tmux is running and stays when you sign out. To use it: "
	    L"tmux attach\n");
	keep_compare();
	return (0);
}

static int
keep_usage(void)
{
	fwprintf(stderr,
	    L"usage: tmux-keep start [-f file] [-L socket-name] "
	    L"[-S socket-path]\n"
	    L"       tmux-keep install [-f]\n"
	    L"       tmux-keep remove [-f]\n");
	return (1);
}

int
wmain(int argc, wchar_t **argv)
{
	SERVICE_TABLE_ENTRYW	table[] = {
		{ (WCHAR *)KEEP_NAME, keep_service_main },
		{ NULL, NULL }
	};
	int			i, force;

	/* Never a DLL from beside this program: see also build.sh. */
	SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

	/* Windows' messages may not be in English: print them as consoles do. */
	setlocale(LC_ALL, ".OCP");

	if (argc < 2)
		return (keep_usage());
	if (wcscmp(argv[1], L"service") == 0 && argc == 2) {
		/* Windows starts this one; for anybody else it fails. */
		return (StartServiceCtrlDispatcherW(table) ? 0 : keep_usage());
	}
	if (wcscmp(argv[1], L"start") == 0) {
		for (i = 2; i < argc; i++) {
			if (argv[i][0] != L'-' || argv[i][1] == L'\0' ||
			    wcschr(L"fLS", argv[i][1]) == NULL)
				return (keep_usage());
			if (argv[i][2] == L'\0' && ++i == argc)
				return (keep_usage());
		}
		return (keep_start(argc, argv));
	}
	force = (argc == 3 && wcscmp(argv[2], L"-f") == 0);
	if ((wcscmp(argv[1], L"install") == 0 ||
	    wcscmp(argv[1], L"remove") == 0) && argc == 2 + force)
		return (keep_administer(argv[1], force));
	return (keep_usage());
}
