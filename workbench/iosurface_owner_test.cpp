/*
 * Whose IOSurface numbers a program may name (drivers/iokit/MiniIOSurface.cpp: IOSurfaceRootUserClient::callerMayUse() and
 * MiniIOSurfaceCopyForCaller(), the two functions cut out of that file unchanged by run.sh, from the lines between "May the calling
 * program name" and their closing brace). The file itself is the kernel's C++ over IOKit, which does not build here: the
 * classes, the locks and the process calls the cut needs are stubs of this test's, and their answers are the test's.
 *
 *   iosurface_owner_test SCENARIO      one scenario a process (no argument: the names)
 */
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

typedef void * task_t;
typedef struct IOLock IOLock;
typedef uint64_t user_addr_t;
#define MINISURF_TABLE_SIZE 4096

/* ---- the kernel's and IOKit's, as the test has them ----------------------------------------------------------- */

static task_t g_current_task;           /* the task of the program that calls */
static int g_platform, g_root, g_pid = 500;
static bool g_surf_lookup_set;
static uint32_t g_surf_lookup;          /* boot-arg surf_lookup */
static unsigned g_logged;               /* IOLog lines said */

static task_t current_task(void) { return g_current_task; }
static void * current_proc(void) { return NULL; }
static int csproc_get_platform_binary(void * p) { (void)p; return g_platform; }
static int kauth_cred_issuser(void * c) { (void)c; return g_root; }
static void * kauth_cred_get(void) { return NULL; }
static int proc_selfpid(void) { return g_pid; }
static void proc_selfname(char * buffer, int size) { snprintf(buffer, (size_t)size, "prog"); }
static bool PE_parse_boot_argn(const char * name, void * value, int size)
{
	(void)name;
	if (!g_surf_lookup_set || size != (int)sizeof(uint32_t)) {
		return false;
	}
	*(uint32_t *)value = g_surf_lookup;
	return true;
}
static void IOLog(const char * format, ...)
{
	va_list arguments;

	(void)format;
	va_start(arguments, format);
	va_end(arguments);
	g_logged++;
}
static void IOLockLock(IOLock * l) { (void)l; }
static void IOLockUnlock(IOLock * l) { (void)l; }

/* ---- the program's surfaces: one table of surfaces (the kernel's), one client per connection, with its refs ----- */

struct MiniIOSurface {
	uint32_t sid;
};

static MiniIOSurface g_table[MINISURF_TABLE_SIZE];
static IOLock * gSurfaceLock = (IOLock *)1;

struct minisurf_client_ref {
	MiniIOSurface * surface;
	bool detached;
};

class IOSurfaceRootUserClient {
public:
	task_t fTask;
	IOSurfaceRootUserClient * fNext;
	minisurf_client_ref fRefs[16];
	uint32_t fRefCount;

	minisurf_client_ref * findRef(uint32_t sid, bool detached)
	{
		for (uint32_t i = 0; i < fRefCount; i++) {
			if (fRefs[i].surface->sid == sid && fRefs[i].detached == detached) {
				return &fRefs[i];
			}
		}
		return NULL;
	}
	static bool callerMayUse(uint32_t sid);
};

static IOSurfaceRootUserClient * gClients;      /* the open ones, under gSurfaceLock */

MiniIOSurface *
MiniIOSurfaceCopy(uint32_t sid)
{
	return sid != 0 && sid < MINISURF_TABLE_SIZE && g_table[sid].sid == sid ? &g_table[sid] : NULL;
}

/* the cut of MiniIOSurface.cpp, unchanged: callerMayUse() and MiniIOSurfaceCopyForCaller() */
#include "callermay.inc"

/* ---- the test's own: a client of a task, holding surfaces; the clients open; the program's identity ----------- */

static IOSurfaceRootUserClient g_clients[4];

static void
reset(void)
{
	gClients = NULL;
	g_current_task = (task_t)0x1000;
	g_platform = 0;
	g_root = 0;
	g_pid = 500;
	g_surf_lookup_set = false;
	g_surf_lookup = 1;
	memset(g_table, 0, sizeof(g_table));
	for (uint32_t s = 1; s < 16; s++) {
		g_table[s].sid = s;
	}
	memset(g_clients, 0, sizeof(g_clients));
}

/* a client of task t, open (on the list) */
static IOSurfaceRootUserClient *
open_client(int i, task_t t)
{
	IOSurfaceRootUserClient * c = &g_clients[i];

	c->fTask = t;
	c->fRefCount = 0;
	c->fNext = gClients;
	gClients = c;
	return c;
}

static void
hold(IOSurfaceRootUserClient * c, uint32_t sid)
{
	c->fRefs[c->fRefCount].surface = &g_table[sid];
	c->fRefs[c->fRefCount].detached = false;
	c->fRefCount++;
}

/* the release of a surface by its client: the ref is taken off the client's list */
static void
release(IOSurfaceRootUserClient * c, uint32_t sid)
{
	for (uint32_t i = 0; i < c->fRefCount; i++) {
		if (c->fRefs[i].surface->sid == sid) {
			c->fRefs[i] = c->fRefs[--c->fRefCount];
			return;
		}
	}
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- scenarios ------------------------------------------------------------------------------------------------- */

/* an app names a surface another program holds: refused, and the surface is not handed out */
static void
sc_other_program_refused(void)
{
	reset();
	IOSurfaceRootUserClient * other = open_client(0, (task_t)0x2000);
	hold(other, 7);
	CHECK(MiniIOSurfaceCopyForCaller(7) == NULL, "an app got another program's surface 7");
	CHECK(!IOSurfaceRootUserClient::callerMayUse(7), "callerMayUse says yes for another program's surface");
}

/* a system program (platform binary) may name any surface */
static void
sc_system_program_allowed(void)
{
	reset();
	IOSurfaceRootUserClient * other = open_client(0, (task_t)0x2000);
	hold(other, 7);
	g_platform = 1;
	CHECK(MiniIOSurfaceCopyForCaller(7) != NULL, "a system program was refused surface 7");
}

/* root may name any surface */
static void
sc_root_allowed(void)
{
	reset();
	IOSurfaceRootUserClient * other = open_client(0, (task_t)0x2000);
	hold(other, 7);
	g_root = 1;
	CHECK(MiniIOSurfaceCopyForCaller(7) != NULL, "root was refused surface 7");
}

/* the app's own surface, and a surface of another client of the same program: allowed */
static void
sc_own_surface_allowed(void)
{
	reset();
	IOSurfaceRootUserClient * mine = open_client(0, g_current_task);
	IOSurfaceRootUserClient * sibling = open_client(1, g_current_task);
	hold(mine, 3);
	hold(sibling, 4);
	hold(mine, 6);
	mine->fRefs[mine->fRefCount - 1].detached = true;       /* let go of, not released yet (IOSurfaceClient's detach) */
	CHECK(MiniIOSurfaceCopyForCaller(3) != NULL, "an app was refused a surface it holds");
	CHECK(MiniIOSurfaceCopyForCaller(4) != NULL, "an app was refused a surface another of its connections holds");
	CHECK(MiniIOSurfaceCopyForCaller(6) != NULL, "an app was refused a surface it is about to release");
	CHECK(MiniIOSurfaceCopyForCaller(5) == NULL, "an app got a surface nobody holds");
}

/* once the app has released a surface, naming it again is refused */
static void
sc_released_refused(void)
{
	reset();
	IOSurfaceRootUserClient * mine = open_client(0, g_current_task);
	hold(mine, 3);
	CHECK(MiniIOSurfaceCopyForCaller(3) != NULL, "a held surface was refused before the release");
	release(mine, 3);
	CHECK(MiniIOSurfaceCopyForCaller(3) == NULL, "a released surface is still handed to the app");
}

/* a client's connection that is gone is not on the list: its surfaces are not the app's to name */
static void
sc_closed_client_refused(void)
{
	reset();
	IOSurfaceRootUserClient * mine = open_client(0, g_current_task);
	hold(mine, 3);
	gClients = NULL;                        /* clientClose(): forgetClient() took it off the list */
	CHECK(MiniIOSurfaceCopyForCaller(3) == NULL, "a surface of a closed connection is still named");
}

/* boot-arg surf_lookup=0 lets the names through (and says so); the default refuses */
static void
sc_surf_lookup_zero(void)
{
	reset();
	IOSurfaceRootUserClient * other = open_client(0, (task_t)0x2000);
	hold(other, 7);
	g_surf_lookup_set = true;
	g_surf_lookup = 0;
	CHECK(MiniIOSurfaceCopyForCaller(7) != NULL, "surf_lookup=0 did not let the name through");
	CHECK(g_logged > 0, "surf_lookup=0 did not say what it let through");
}

static void
sc_default_refuses(void)
{
	reset();
	IOSurfaceRootUserClient * other = open_client(0, (task_t)0x2000);
	hold(other, 7);
	CHECK(MiniIOSurfaceCopyForCaller(7) == NULL, "without surf_lookup the name was let through");
	CHECK(g_logged == 1, "the refusal was not said once (%u)", g_logged);
}

int
main(int argc, char ** argv)
{
	static const char * const names[] = {
		"other_program_refused", "system_program_allowed", "root_allowed", "own_surface_allowed", "released_refused",
		"closed_client_refused", "surf_lookup_zero", "default_refuses",
	};
	const char * which = argc > 1 ? argv[1] : NULL;

	if (which == NULL) {
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			printf("%s\n", names[i]);
		}
		return 0;
	}
	if (strcmp(which, "other_program_refused") == 0) sc_other_program_refused();
	else if (strcmp(which, "system_program_allowed") == 0) sc_system_program_allowed();
	else if (strcmp(which, "root_allowed") == 0) sc_root_allowed();
	else if (strcmp(which, "own_surface_allowed") == 0) sc_own_surface_allowed();
	else if (strcmp(which, "released_refused") == 0) sc_released_refused();
	else if (strcmp(which, "closed_client_refused") == 0) sc_closed_client_refused();
	else if (strcmp(which, "surf_lookup_zero") == 0) sc_surf_lookup_zero();
	else if (strcmp(which, "default_refuses") == 0) sc_default_refuses();
	else {
		fprintf(stderr, "no scenario %s\n", which);
		return 2;
	}
	fprintf(stderr, "%s: %s\n", which, failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
