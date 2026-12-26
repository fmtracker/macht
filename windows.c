/* Windows: players from the system media sessions (what the media flyout
 * shows; Windows 10 1809 or later), HTTP through System32's curl.exe.
 *
 * WinRT is called straight from C. The interfaces below are cut down to the
 * methods we use, in the order of Windows.Media.Control's metadata. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <ctype.h>
#include <errno.h>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "macht.h"

const char plat_players_name[] = "media sessions";
static HANDLE stop_event;
static int use_stderr;
static char state_dir[MAX_PATH], log_path[MAX_PATH + 16];
static wchar_t curl_path[MAX_PATH + 16];

/* ---- logging, time, signals ---- */

void plat_log(const char *line)
{
	if (use_stderr) {
		fprintf(stderr, "macht: %s\n", line);
		fflush(stderr);
		return;
	}
	if (!log_path[0])
		return;
	FILE *f = fopen(log_path, "ab");
	if (!f)
		return;
	fseek(f, 0, SEEK_END);
	if (ftell(f) > 1 << 20) { /* keep one old log, at most 2 MB in all */
		char old[sizeof log_path + 4];
		fclose(f);
		snprintf(old, sizeof old, "%s.old", log_path);
		MoveFileExA(log_path, old, MOVEFILE_REPLACE_EXISTING);
		if (!(f = fopen(log_path, "ab")))
			return;
	}
	SYSTEMTIME t;
	GetLocalTime(&t);
	fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
		t.wSecond, line);
	fclose(f);
}

int64_t mono_ms(void)
{
	ULONGLONG t; /* 100 ns, not counting sleep and hibernation */
	QueryUnbiasedInterruptTime(&t);
	return (int64_t)(t / 10000);
}

static void request_stop(void)
{
	stop = 1;
	SetEvent(stop_event);
}

static BOOL WINAPI on_ctrl(DWORD type)
{
	request_stop();
	if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT)
		Sleep(4500); /* Windows ends us when this returns; let main finish first */
	return TRUE;
}

/* A hidden window hears logoff, shutdown and `taskkill /im macht.exe`. */
static LRESULT CALLBACK on_message(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_QUERYENDSESSION:
		return TRUE;
	case WM_ENDSESSION:
		if (wp) { /* we may be killed once this returns */
			stop = 1;
			finish();
			logmsg("stopped: the session ends");
			ExitProcess(0);
		}
		return 0;
	case WM_CLOSE:
		request_stop();
		return 0;
	}
	return DefWindowProcW(w, msg, wp, lp);
}

void plat_sleep_until(int64_t when)
{
	for (;;) { /* messages only arrive here, between polls, never in the middle of one */
		MSG m;
		while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE))
			DispatchMessageW(&m);
		int64_t left = when - mono_ms();
		if (stop || left <= 0)
			return;
		MsgWaitForMultipleObjects(1, &stop_event, FALSE, (DWORD)left, QS_ALLINPUT);
	}
}

static int handle_ok(DWORD which)
{
	HANDLE h = GetStdHandle(which);
	return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

int plat_init(void)
{
	stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);

	/* No console of our own: share the terminal we were started from, if any;
	 * otherwise log to a file. */
	int out_ok = handle_ok(STD_OUTPUT_HANDLE), err_ok = handle_ok(STD_ERROR_HANDLE);
	if ((!out_ok || !err_ok) && AttachConsole(ATTACH_PARENT_PROCESS)) {
		if (!out_ok && freopen("CONOUT$", "w", stdout))
			out_ok = 1;
		if (!err_ok && freopen("CONOUT$", "w", stderr))
			err_ok = 1;
	}
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleCtrlHandler(on_ctrl, TRUE);
	use_stderr = err_ok;

	const char *base = getenv("LOCALAPPDATA");
	if (base && *base)
		snprintf(state_dir, sizeof state_dir, "%s\\macht", base);
	else if ((base = getenv("USERPROFILE")) && *base)
		snprintf(state_dir, sizeof state_dir, "%s\\AppData\\Local\\macht", base);
	if (state_dir[0] && (CreateDirectoryA(state_dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS))
		snprintf(log_path, sizeof log_path, "%s\\macht.log", state_dir);

	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = on_message;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = L"macht";
	if (!RegisterClassW(&wc) ||
	    !CreateWindowExW(0, L"macht", L"macht", WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL))
		logmsg("no window (error %lu): logoff and taskkill end macht without clearing now-playing",
		       GetLastError());

	UINT n = GetSystemDirectoryW(curl_path, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
		wcscpy(curl_path, L"C:\\Windows\\System32");
	wcscat(curl_path, L"\\curl.exe");

	if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) {
		logmsg("cannot start the Windows Runtime");
		return -1;
	}
	return 0;
}

/* ---- files ---- */

int plat_state_dir(char *dir, size_t size)
{
	if (!log_path[0]) {
		logmsg("cannot create %s", state_dir[0] ? state_dir : "%LOCALAPPDATA%\\macht");
		return -1;
	}
	snprintf(dir, size, "%s", state_dir);
	return 0;
}

int plat_lock(const char *path)
{
	/* Nobody else may open the file while we hold it; Windows lets go when we exit. */
	HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h != INVALID_HANDLE_VALUE)
		return 0;
	return GetLastError() == ERROR_SHARING_VIOLATION ? 1 : -1;
}

int plat_sync(int fd) { return _commit(fd); }
void plat_sync_dir(void) {}

int plat_truncate(int fd, long long len)
{
	HANDLE h = (HANDLE)_get_osfhandle(fd);
	LARGE_INTEGER at;
	at.QuadPart = len;
	return h != INVALID_HANDLE_VALUE && SetFilePointerEx(h, at, NULL, FILE_BEGIN) && SetEndOfFile(h) ? 0 : -1;
}

int plat_replace(const char *from, const char *to)
{
	if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		return 0;
	errno = EACCES;
	return -1;
}

/* ---- curl ---- */

struct feed { HANDLE h; const char *p; size_t n; };

static DWORD WINAPI feed_stdin(void *arg)
{
	struct feed *f = arg;
	DWORD k;
	while (f->n > 0 && WriteFile(f->h, f->p, f->n > 65536 ? 65536 : (DWORD)f->n, &k, NULL)) {
		f->p += k;
		f->n -= k;
	}
	CloseHandle(f->h);
	return 0;
}

int plat_curl(const char *config, size_t len, char *out, size_t outcap, int abortable)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE in_r, in_w, out_r, out_w, err;
	static int warned;
	out[0] = 0;
	if (!CreatePipe(&in_r, &in_w, &sa, 0))
		return -1;
	if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
		CloseHandle(in_r);
		CloseHandle(in_w);
		return -1;
	}
	SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
	err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);

	/* The child gets these three handles and nothing else of ours. */
	HANDLE pass[3] = { in_r, out_w, err };
	static char attr_mem[256];
	LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_mem;
	SIZE_T attr_size = sizeof attr_mem;
	BOOL ok = err != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
	if (ok) {
		ok = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof pass, NULL, NULL);
		STARTUPINFOEXW si = { 0 };
		si.StartupInfo.cb = sizeof si;
		si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		si.StartupInfo.hStdInput = in_r;
		si.StartupInfo.hStdOutput = out_w;
		si.StartupInfo.hStdError = err;
		si.lpAttributeList = attrs;
		wchar_t cmd[MAX_PATH + 64];
		_snwprintf(cmd, sizeof cmd / sizeof *cmd, L"\"%ls\" -q --config -", curl_path);
		cmd[sizeof cmd / sizeof *cmd - 1] = 0;
		PROCESS_INFORMATION pi;
		ok = ok && CreateProcessW(curl_path, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
					  NULL, NULL, &si.StartupInfo, &pi);
		DeleteProcThreadAttributeList(attrs);
		if (ok) {
			warned = 0;
			CloseHandle(pi.hThread);
			CloseHandle(in_r);
			CloseHandle(out_w);
			CloseHandle(err);

			struct feed f = { in_w, config, len };
			HANDLE writer = CreateThread(NULL, 64 * 1024, feed_stdin, &f, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
			if (!writer)
				feed_stdin(&f);
			size_t n = 0;
			int dead = 0;
			int64_t deadline = mono_ms() + 30000;
			for (;;) {
				DWORD avail = 0, k = 0;
				if (!PeekNamedPipe(out_r, NULL, 0, NULL, &avail, NULL))
					break; /* curl is done and its stdout closed */
				if (avail) {
					char sink[512];
					int keep = n + 1 < outcap;
					DWORD room = keep ? (DWORD)(outcap - 1 - n) : sizeof sink;
					if (!ReadFile(out_r, keep ? out + n : sink, avail < room ? avail : room, &k, NULL))
						break;
					if (keep)
						n += k;
					continue;
				}
				if ((abortable && stop) || mono_ms() >= deadline) {
					if (!stop)
						logmsg("curl took too long, killed it");
					dead = 1;
					break;
				}
				WaitForSingleObject(pi.hProcess, 10);
			}
			out[n] = 0;
			int64_t left = deadline - mono_ms();
			if (!dead && WaitForSingleObject(pi.hProcess, left > 0 ? (DWORD)left : 0) != WAIT_OBJECT_0)
				dead = 1;
			if (dead) {
				TerminateProcess(pi.hProcess, 1);
				WaitForSingleObject(pi.hProcess, 5000);
			}
			DWORD code = 1;
			GetExitCodeProcess(pi.hProcess, &code);
			CloseHandle(pi.hProcess);
			CloseHandle(out_r);
			if (writer) { /* curl is gone, so its writes fail and it ends */
				WaitForSingleObject(writer, INFINITE);
				CloseHandle(writer);
			}
			return dead ? -1 : (int)code;
		}
	}
	if (!warned)
		logmsg("cannot run %ls (error %lu); macht needs Windows 10 1803 or later", curl_path, GetLastError());
	warned = 1;
	CloseHandle(in_r);
	CloseHandle(in_w);
	CloseHandle(out_r);
	CloseHandle(out_w);
	if (err != INVALID_HANDLE_VALUE)
		CloseHandle(err);
	return -1;
}

/* ---- media sessions ---- */

#define INSPECTABLE(T)                                                     \
	HRESULT(STDMETHODCALLTYPE *QueryInterface)(T *, REFIID, void **); \
	ULONG(STDMETHODCALLTYPE *AddRef)(T *);                            \
	ULONG(STDMETHODCALLTYPE *Release)(T *);                           \
	HRESULT(STDMETHODCALLTYPE *GetIids)(T *, ULONG *, IID **);        \
	HRESULT(STDMETHODCALLTYPE *GetRuntimeClassName)(T *, HSTRING *);  \
	HRESULT(STDMETHODCALLTYPE *GetTrustLevel)(T *, int *);
#define INTERFACE_OF(T, ...)  \
	typedef struct T T;   \
	struct T {            \
		const struct { INSPECTABLE(T) __VA_ARGS__ } *v; \
	};
#define METHOD(T, name, ...) HRESULT(STDMETHODCALLTYPE *name)(T *, __VA_ARGS__);

INTERFACE_OF(AsyncInfo, /* IAsyncInfo */
	METHOD(AsyncInfo, get_Id, UINT32 *)
	METHOD(AsyncInfo, get_Status, int *)
	METHOD(AsyncInfo, get_ErrorCode, HRESULT *)
	HRESULT(STDMETHODCALLTYPE *Cancel)(AsyncInfo *);)
INTERFACE_OF(AsyncOp, /* IAsyncOperation<T> */
	METHOD(AsyncOp, put_Completed, void *)
	METHOD(AsyncOp, get_Completed, void **)
	METHOD(AsyncOp, GetResults, void **))
INTERFACE_OF(List, /* IVectorView<T> */
	METHOD(List, GetAt, UINT32, void **)
	METHOD(List, get_Size, UINT32 *))
INTERFACE_OF(IntRef, /* IReference<MediaPlaybackType> */
	METHOD(IntRef, get_Value, int *))
INTERFACE_OF(ManagerStatics, /* IGlobalSystemMediaTransportControlsSessionManagerStatics */
	METHOD(ManagerStatics, RequestAsync, AsyncOp **))
INTERFACE_OF(Manager, /* IGlobalSystemMediaTransportControlsSessionManager */
	METHOD(Manager, GetCurrentSession, void **)
	METHOD(Manager, GetSessions, List **))
INTERFACE_OF(PlaybackInfo, /* ...SessionPlaybackInfo */
	METHOD(PlaybackInfo, get_Controls, void **)
	METHOD(PlaybackInfo, get_PlaybackStatus, int *))
INTERFACE_OF(Timeline, /* ...SessionTimelineProperties; TimeSpan and DateTime in 100 ns */
	METHOD(Timeline, get_StartTime, INT64 *)
	METHOD(Timeline, get_EndTime, INT64 *)
	METHOD(Timeline, get_MinSeekTime, INT64 *)
	METHOD(Timeline, get_MaxSeekTime, INT64 *)
	METHOD(Timeline, get_Position, INT64 *)
	METHOD(Timeline, get_LastUpdatedTime, INT64 *))
INTERFACE_OF(MediaProps, /* ...SessionMediaProperties */
	METHOD(MediaProps, get_Title, HSTRING *)
	METHOD(MediaProps, get_Subtitle, HSTRING *)
	METHOD(MediaProps, get_AlbumArtist, HSTRING *)
	METHOD(MediaProps, get_Artist, HSTRING *)
	METHOD(MediaProps, get_AlbumTitle, HSTRING *)
	METHOD(MediaProps, get_TrackNumber, int *)
	METHOD(MediaProps, get_Genres, void **)
	METHOD(MediaProps, get_AlbumTrackCount, int *)
	METHOD(MediaProps, get_PlaybackType, IntRef **))
INTERFACE_OF(Session, /* IGlobalSystemMediaTransportControlsSession */
	METHOD(Session, get_SourceAppUserModelId, HSTRING *)
	METHOD(Session, TryGetMediaPropertiesAsync, AsyncOp **)
	METHOD(Session, GetTimelineProperties, Timeline **)
	METHOD(Session, GetPlaybackInfo, PlaybackInfo **))

static const IID iid_async_info = { 0x00000036, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
static const IID iid_manager_statics = { 0x2050c4ee, 0x11a0, 0x57de, { 0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45 } };
enum { STARTED = 0, COMPLETED = 1 };        /* AsyncStatus */
enum { PLAYING = 4 };                       /* ...SessionPlaybackStatus */
enum { VIDEO = 2 };                         /* MediaPlaybackType */

static Manager *manager;

static HRESULT await(AsyncOp *op, void **result)
{
	AsyncInfo *info;
	int status = STARTED;
	HRESULT hr = op->v->QueryInterface(op, &iid_async_info, (void **)&info);
	if (FAILED(hr))
		return hr;
	int64_t deadline = mono_ms() + 3000;
	while (SUCCEEDED(hr = info->v->get_Status(info, &status)) && status == STARTED && mono_ms() < deadline)
		Sleep(2);
	if (SUCCEEDED(hr) && status == COMPLETED) {
		hr = op->v->GetResults(op, result);
	} else {
		if (status == STARTED)
			info->v->Cancel(info);
		hr = E_FAIL;
	}
	info->v->Release(info);
	return hr;
}

static int get_manager(void)
{
	static const wchar_t cls[] = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
	static int warned;
	HSTRING_HEADER header;
	HSTRING name;
	ManagerStatics *statics;
	AsyncOp *op;
	HRESULT hr = WindowsCreateStringReference(cls, sizeof cls / sizeof *cls - 1, &header, &name);
	if (SUCCEEDED(hr))
		hr = RoGetActivationFactory(name, &iid_manager_statics, (void **)&statics);
	if (SUCCEEDED(hr)) {
		hr = statics->v->RequestAsync(statics, &op);
		statics->v->Release(statics);
		if (SUCCEEDED(hr)) {
			hr = await(op, (void **)&manager);
			op->v->Release(op);
		}
	}
	if (FAILED(hr) || !manager) {
		manager = NULL;
		if (!warned)
			logmsg("cannot read the media sessions (0x%08lx); macht needs Windows 10 1809 or later",
			       (unsigned long)hr);
		warned = 1;
		return -1;
	}
	warned = 0;
	return 0;
}

/* Takes h. At most 1000 UTF-16 units: more than femme's 800 bytes in any script. */
static void utf8(HSTRING h, char *dst, int cap)
{
	UINT32 len = 0;
	const wchar_t *w = h ? WindowsGetStringRawBuffer(h, &len) : NULL;
	int n = w && len ? WideCharToMultiByte(CP_UTF8, 0, w, len > 1000 ? 1000 : len, dst, cap - 1, NULL, NULL) : 0;
	dst[n > 0 ? n : 0] = 0;
	if (h)
		WindowsDeleteString(h);
}
#define TEXT_OF(obj, method, dst)                         \
	do {                                              \
		HSTRING h_ = NULL;                        \
		if (FAILED((obj)->v->method((obj), &h_))) \
			h_ = NULL;                        \
		utf8(h_, dst, sizeof dst);                \
	} while (0)

/* A short lowercase name from an app's ID. Programs: "Spotify.exe" or a path to it becomes
 * "spotify". Store apps ("Publisher.Name_hash!Entry", where Entry is often just "App"):
 * "AppleInc.AppleMusicWin_nzyj5cx40ttqa!App" becomes "applemusicwin". */
static void app_name(const char *id, char *dst, size_t cap)
{
	const char *s = id, *end = id + strlen(id), *bang = strchr(id, '!');
	if (bang) {
		end = memchr(id, '_', bang - id);
		if (!end)
			end = bang;
		for (const char *p = id; p < end; p++)
			if (*p == '.')
				s = p + 1;
	} else {
		for (const char *p = id; *p; p++)
			if (*p == '\\' || *p == '/')
				s = p + 1;
	}
	size_t n = 0;
	for (; s + n < end && n + 1 < cap; n++)
		dst[n] = tolower((unsigned char)s[n]);
	dst[n] = 0;
	if (!bang && n > 4 && strcmp(dst + n - 4, ".exe") == 0)
		dst[n - 4] = 0;
}

static char app_id[512], name[128], inst[600], artist[4096], title[4096], album[4096], album_artist[4096];

int plat_players(void)
{
	List *list;
	if (!manager && get_manager())
		return -1;
	if (FAILED(manager->v->GetSessions(manager, &list))) { /* the media service restarted: ask again */
		manager->v->Release(manager);
		manager = NULL;
		return -1;
	}
	UINT32 count = 0;
	list->v->get_Size(list, &count);
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	INT64 now = (INT64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
	uint64_t seen_ids[32];

	for (UINT32 i = 0; i < count && i < 32 && !stop; i++) {
		Session *s;
		if (FAILED(list->v->GetAt(list, i, (void **)&s)))
			continue;
		TEXT_OF(s, get_SourceAppUserModelId, app_id);
		app_name(app_id, name, sizeof name);
		uint64_t id = 14695981039346656037ULL; /* one app may have several sessions, like browser tabs */
		for (const char *p = app_id; *p; p++)
			id = (id ^ (unsigned char)*p) * 1099511628211ULL;
		int same = 0;
		for (UINT32 j = 0; j < i; j++)
			same += seen_ids[j] == id;
		seen_ids[i] = id;
		snprintf(inst, sizeof inst, "%s#%d", app_id, same);

		int status = 0, type = 0;
		PlaybackInfo *info;
		if (SUCCEEDED(s->v->GetPlaybackInfo(s, &info)) && info) {
			info->v->get_PlaybackStatus(info, &status);
			info->v->Release(info);
		}
		INT64 start = 0, end = 0, pos = 0, updated = 0;
		Timeline *tl;
		if (SUCCEEDED(s->v->GetTimelineProperties(s, &tl)) && tl) {
			tl->v->get_StartTime(tl, &start);
			tl->v->get_EndTime(tl, &end);
			tl->v->get_Position(tl, &pos);
			tl->v->get_LastUpdatedTime(tl, &updated);
			tl->v->Release(tl);
		}
		artist[0] = title[0] = album[0] = album_artist[0] = 0;
		AsyncOp *op;
		MediaProps *mp = NULL;
		if (SUCCEEDED(s->v->TryGetMediaPropertiesAsync(s, &op)) && op) {
			if (FAILED(await(op, (void **)&mp)))
				mp = NULL;
			op->v->Release(op);
		}
		if (mp) {
			TEXT_OF(mp, get_Title, title);
			TEXT_OF(mp, get_Artist, artist);
			TEXT_OF(mp, get_AlbumTitle, album);
			TEXT_OF(mp, get_AlbumArtist, album_artist);
			IntRef *r = NULL;
			if (SUCCEEDED(mp->v->get_PlaybackType(mp, &r)) && r) {
				r->v->get_Value(r, &type);
				r->v->Release(r);
			}
			mp->v->Release(mp);
		}
		s->v->Release(s);

		long long length = end > start ? (end - start) / 10000 : -1;
		long long at = pos >= start ? (pos - start) / 10000 : -1;
		if (at >= 0 && status == PLAYING && updated > 0 && now > updated)
			at += (now - updated) / 10000; /* apps report the position only now and then */
		if (length > 0 && at > length)
			at = length;
		struct track t = {
			.inst = inst, .name = name, .artist = artist, .title = title, .album = album,
			.album_artist = album_artist, .url = "", .pos_ms = at, .length_ms = length,
			.playing = status == PLAYING, .video = type == VIDEO,
		};
		see(&t);
	}
	list->v->Release(list);
	return 0;
}

/* The media sessions give one artist string; there is no list to pick from. */
void plat_first_artists(const char *inst, char *artist, char *album_artist)
{
	(void)inst;
	(void)artist;
	(void)album_artist;
}
