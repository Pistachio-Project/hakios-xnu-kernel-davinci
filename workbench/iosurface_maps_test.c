/*
 * Why the memory of an IOSurface stayed held after the surface and its GPU buffer were both given back (run 223150: ~450 surfaces,
 * 1.2 GB, "still held after its surface went: 2 holders" for every one), as a model of what XNU does with mappings, run as a host
 * program. It is a model of kernel/IOKit code that cannot run here -- IOMemoryDescriptor::makeMapping, IOMemoryMap::copyCompatible,
 * IOMemoryMap::taggedRelease, IOMemoryMap::free and IOUserClient::removeMappingForDescriptor of xnu-12377 (iokit/Kernel/
 * IOMemoryDescriptor.cpp, IOUserClient.cpp) -- kept to the rules that matter, so that what drivers/iokit/BoardGPU.cpp dropUserMaps()
 * relies on is written down and checked:
 *
 *   - a mapping is kept alive by its descriptor's list of mappings and by whoever asked for it; it frees itself when the last of
 *     the latter lets go (taggedRelease(tag, 2)), and gives its descriptor back then;
 *   - a new mapping with kIOMapAnywhere is made out of an existing one of the same descriptor and task that merely contains its range
 *     (copyCompatible does not look at the address then), as a mapping inside it, which holds the one it is inside (fSuperMap);
 *   - IOConnectUnmapMemory64 finds the mapping to end with such a request (kIOMapReference), and takes out of the connection's list
 *     the object it gets: the first compatible mapping in the descriptor's list, which is not the program's mapping of the buffer
 *     when the surface's own view of the whole memory (MiniIOSurface addRef) is in the list before it.
 *
 *   iosurface_maps_test
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct map;

struct desc {
	int holders;                    /* retain count: the surface's own, and every mapping's */
	struct map * list[8];           /* _mappings (retained by the descriptor's set: one of a mapping's two references) */
	int count;
};

struct map {
	int refs;                       /* the set's, and every holder's (the caller, a connection's list, a mapping inside it) */
	struct desc * memory;
	struct map * super;             /* fSuperMap: the mapping this one is inside */
	unsigned task;
	unsigned long offset, length;
	bool freed;
};

#define ALLOC_PAGE 4096ul

static struct desc *
desc_make(void)
{
	struct desc * d = calloc(1, sizeof(*d));

	d->holders = 1;
	return d;
}

static void map_release(struct map * m);

static void
map_free(struct map * m)
{
	struct desc * d = m->memory;

	for (int i = 0; i < d->count; i++) {
		if (d->list[i] == m) {
			d->list[i] = d->list[--d->count];
			break;
		}
	}
	m->freed = true;
	d->holders--;                   /* fMemory.reset() */
	m->refs--;                      /* (the set's reference, dropped with the entry) */
	if (m->super != NULL) {
		struct map * s = m->super;

		m->super = NULL;
		map_release(s);
	}
}

/* taggedRelease(tag, 2): freed when the count falls below 2, the descriptor's list being one of the two */
static void
map_release(struct map * m)
{
	if (--m->refs < 2) {
		map_free(m);
	}
}

/* copyCompatible() for a request in the same task, kIOMapAnywhere */
static struct map *
compatible(struct map * existing, struct map * request)
{
	if (existing->task != request->task || existing->freed) {
		return NULL;
	}
	if (request->offset < existing->offset) {
		return NULL;
	}
	if (request->offset - existing->offset + request->length > existing->length) {
		return NULL;
	}
	existing->refs++;               /* taggedTryRetain */
	if (existing->length == request->length && request->offset == existing->offset) {
		return existing;        /* (the very same mapping: the request is not needed) */
	}
	request->super = existing;
	return request;
}

/* IOMemoryDescriptor::makeMapping(): returns the mapping, retained for the caller */
static struct map *
make_mapping(struct desc * d, unsigned task, unsigned long offset, unsigned long length, bool reference)
{
	struct map * request = calloc(1, sizeof(*request));
	struct map * result = NULL;

	request->refs = 1;
	request->task = task;
	request->offset = offset;
	request->length = length;
	for (int i = 0; i < d->count && result == NULL; i++) {
		result = compatible(d->list[i], request);
	}
	if (result == NULL && reference) {
		free(request);
		return NULL;
	}
	if (result == NULL) {
		result = request;
	}
	if (result != request) {
		free(request);          /* (an existing mapping is the answer) */
	} else {
		result->memory = d;     /* a new one, or one inside another: put into the descriptor's list */
		d->holders++;           /* setMemoryDescriptor() */
		d->list[d->count++] = result;
		result->refs++;         /* the descriptor's set */
	}
	return result;
}

/* the connection's list of mappings (IOUserClient::mappings) */
struct connection {
	struct map * list[16];
	int count;
};

/* is_io_connect_map_memory_into_task() */
static struct map *
connect_map(struct connection * c, struct desc * d, unsigned task, unsigned long offset, unsigned long length)
{
	struct map * m = make_mapping(d, task, offset, length, false);

	c->list[c->count++] = m;        /* setObject() */
	/* (the caller's own reference is let go: the list's is the one that stays) */
	return m;
}

/* is_io_connect_unmap_memory_from_task(): a mapping by reference of the buffer's range, taken out of the list if it is in it */
static void
connect_unmap(struct connection * c, struct desc * d, unsigned task, unsigned long offset, unsigned long length)
{
	struct map * m = make_mapping(d, task, offset, length, true);

	if (m == NULL) {
		return;
	}
	for (int i = 0; i < c->count; i++) {
		if (c->list[i] == m) {
			c->list[i] = c->list[--c->count];
			m->refs--;      /* removeObject(): the list's reference */
			break;
		}
	}
	map_release(m);                 /* the caller's */
}

/* IOUserClient::removeMappingForDescriptor() until there is none, each let go: what dropUserMaps() does */
static int
connection_drop(struct connection * c, struct desc * d)
{
	int dropped = 0;

	for (int i = 0; i < c->count;) {
		struct map * m = c->list[i];

		if (m->memory == d) {
			c->list[i] = c->list[--c->count];
			m->refs--;
			map_release(m);
			dropped++;
		} else {
			i++;
		}
	}
	return dropped;
}

static int failed;

#define CHECK(condition, ...) do { \
		if (!(condition)) { \
			printf("FAILED %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
			failed = 1; \
		} \
	} while (0)

/* the surface: one page of shared state, then the pixels; the GPU's buffer: the pixels */
#define PIXELS 1456ul * ALLOC_PAGE
#define WHOLE  (ALLOC_PAGE + PIXELS)

/* the program maps the buffer for itself, unmaps it, and the buffer and the surface go: how many hold the memory then */
static int
run(bool surface_view_first, bool drop_at_close, int * dropped)
{
	struct desc * memory = desc_make();
	struct connection gpu = { { NULL }, 0 };
	struct map * view = NULL;

	if (surface_view_first) {
		/* the window server's IOSurface client: the whole memory, held by the client's reference (kept in `view`) */
		view = make_mapping(memory, 1, 0, WHOLE, false);
	}
	connect_map(&gpu, memory, 1, ALLOC_PAGE, PIXELS);                        /* IOConnectMapMemory64 on the buffer */
	connect_unmap(&gpu, memory, 1, ALLOC_PAGE, PIXELS);                      /* the program's IOConnectUnmapMemory64 */
	*dropped = 0;
	if (drop_at_close) {
		*dropped = connection_drop(&gpu, memory);                        /* the buffer is given back */
	}
	if (view != NULL) {
		map_release(view);                                               /* the client lets the surface go */
	}
	memory->holders--;                                                       /* the surface is freed: its own reference */
	return memory->holders;
}

/* is `m` still in the connection's list (the program's mapping, in use) */
static bool
listed(struct connection * c, struct map * m)
{
	for (int i = 0; i < c->count; i++) {
		if (c->list[i] == m) {
			return true;
		}
	}
	return false;
}

/*
 * The surface is taken again by the same connection while its first buffer is still left for the GPU to finish (reap()), and
 * mapped: the first buffer's close comes after that. The drop finds mappings by the memory, not the buffer -- the live one would
 * be taken with the stale one unless dropUserMaps() leaves them while the connection has a buffer of that surface (`guard`).
 * Returns the holders left at the end; *live_kept: the live mapping was still listed after the first buffer's reap.
 */
static int
reimport(bool guard, bool * live_kept)
{
	struct desc * memory = desc_make();
	struct connection gpu = { { NULL }, 0 };
	struct map * view = make_mapping(memory, 1, 0, WHOLE, false);
	struct map * live;
	bool second_open = true;

	connect_map(&gpu, memory, 1, ALLOC_PAGE, PIXELS);                        /* the first buffer, mapped */
	connect_unmap(&gpu, memory, 1, ALLOC_PAGE, PIXELS);                      /* unmapped (stays listed: inside the view) */
	/* the first buffer is given back while the GPU is busy with it: left; the surface is taken again, and mapped */
	live = connect_map(&gpu, memory, 1, ALLOC_PAGE, PIXELS);
	if (!(guard && second_open)) {                                           /* reap() of the first buffer */
		connection_drop(&gpu, memory);
	}
	*live_kept = listed(&gpu, live);
	connect_unmap(&gpu, memory, 1, ALLOC_PAGE, PIXELS);                      /* the second buffer: unmapped, closed */
	second_open = false;
	connection_drop(&gpu, memory);
	map_release(view);
	memory->holders--;
	return memory->holders;
}

int
main(void)
{
	bool live_kept;

	int dropped;

	/* no view of the surface in the program: the unmap finds the program's own mapping, nothing is left */
	CHECK(run(false, false, &dropped) == 0, "alone: the memory is held after unmap");

	/* the surface's view comes first: the unmap takes out a mapping inside the view, not the program's, which stays with the view it
	 * is inside: two holders for as long as the connection lives (the 5 s line's "2 holders") */
	CHECK(run(true, false, &dropped) == 2, "view first, nothing dropped: expected the two holders of the log");

	/* dropUserMaps(): the buffer's mappings still listed go with it, and with them the view they were inside */
	CHECK(run(true, true, &dropped) == 0, "view first, dropped at close: the memory is still held");
	CHECK(dropped == 1, "one stale mapping dropped, got %d", dropped);

	/* and a buffer whose program unmapped it properly has nothing for the drop to find */
	CHECK(run(false, true, &dropped) == 0 && dropped == 0, "alone, dropped at close: nothing to find, nothing held");

	/* a buffer of the same surface taken again before the first one's (late) close: its live mapping stays, and all go at its close */
	CHECK(reimport(true, &live_kept) == 0 && live_kept, "taken again: the live mapping was dropped, or memory held at the end");
	CHECK(reimport(false, &live_kept) == 0 && !live_kept, "model: without the look, the live mapping goes with the stale one");

	if (failed) {
		return 1;
	}
	printf("iosurface_maps_test: ok\n");
	return 0;
}
