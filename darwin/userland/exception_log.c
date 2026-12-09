/*
 * An Objective-C exception nothing catches, named in the run log before the process aborts (libhakios-exc.dylib,
 * inserted into every application and into Spotlight, which is a hidden one that @apps leaves out:
 * root26-darwin.sh). The abort is objc_terminate after objc_exception_throw, and CoreFoundation's own
 * "*** Terminating app due to uncaught exception" text goes to an stderr that is /dev/null here. An exception
 * thrown in a dispatch block ends the same way (libdispatch does not catch: the unwinder finds no handler,
 * std::terminate runs objc_terminate, which calls the handler installed here), so it is named as well.
 *
 * One line:  hakios: exception PROCESS[PID]: NAME: REASON      (the reason cut to 400 characters, on one line)
 * then, one line each, up to 20 return addresses of the throw (callStackReturnAddresses; callStackSymbols when
 * there are none), the same slid addresses as the kernel's "hakios: crash" line, whose "slide" is subtracted:
 *            hakios: exception PROCESS[PID]:  #N 0xADDRESS
 *
 * No link-time dependence on Objective-C: everything is found with dlsym. Nothing runs until an exception is
 * uncaught. The handler runs once (a static guard: an exception thrown inside it is not named again), and takes
 * no lock. The previous handler (CoreFoundation's) is called after.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void *id_t_;
typedef void (*handler_t)(id_t_);

static handler_t previous_handler;
static volatile int running;
static void *msg_send;   /* (objc_msgSend: called through exact prototypes, not as a variadic function: arm64 passes those on the stack) */
static void *(*selector)(const char *);

static void
say(const char *format, ...)
{
	char line[640];
	va_list ap;
	int n, console;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	/* (the console, as the other libraries: an application's own standard error is /dev/null) */
	if ((console = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
		write(console, line, (size_t)n);
		close(console);
	} else {
		write(2, line, (size_t)n);
	}
}

static id_t_
send0(id_t_ object, const char *name)
{
	return ((id_t_ (*)(id_t_, void *))msg_send)(object, selector(name));
}

static id_t_
send_index(id_t_ object, unsigned long index)
{
	return ((id_t_ (*)(id_t_, void *, unsigned long))msg_send)(object, selector("objectAtIndex:"), index);
}

/* the UTF-8 of an NSString, or NULL */
static const char *
utf8(id_t_ string)
{
	return string != NULL ? (const char *)send0(string, "UTF8String") : NULL;
}

static void
uncaught(id_t_ exception)
{
	if (exception != NULL && !__sync_lock_test_and_set(&running, 1)) {
		id_t_ addresses = send0(exception, "callStackReturnAddresses");
		long count = addresses != NULL ? (long)send0(addresses, "count") : 0;
		const char *name = utf8(send0(exception, "name"));
		const char *reason = utf8(send0(exception, "reason"));
		char text[401];
		const char *program = getprogname();
		int pid = getpid();

		snprintf(text, sizeof(text), "%s", reason != NULL ? reason : "(no reason)");
		for (char *c = text; *c != 0; c++) {
			if (*c == '\n' || *c == '\r') {
				*c = ' ';
			}
		}
		say("hakios: exception %s[%d]: %.100s: %s\n", program, pid, name != NULL ? name : "?", text);
		if (count > 0) {
			for (long i = 0; i < count && i < 20; i++) {
				id_t_ number = send_index(addresses, (unsigned long)i);
				unsigned long a = number != NULL ? (unsigned long)send0(number, "unsignedLongValue") : 0;

				say("hakios: exception %s[%d]:  #%ld %#lx\n", program, pid, i, a);
			}
		} else {
			id_t_ symbols = send0(exception, "callStackSymbols");
			long n = symbols != NULL ? (long)send0(symbols, "count") : 0;

			for (long i = 0; i < n && i < 20; i++) {
				const char *s = utf8(send_index(symbols, (unsigned long)i));

				say("hakios: exception %s[%d]:  #%ld %.300s\n", program, pid, i, s != NULL ? s : "?");
			}
		}
	}
	if (previous_handler != NULL) {
		previous_handler(exception);
	}
}

__attribute__((constructor))
static void
exception_log_init(void)
{
	handler_t (*set)(handler_t) = (handler_t (*)(handler_t))dlsym(RTLD_DEFAULT, "objc_setUncaughtExceptionHandler");

	msg_send = dlsym(RTLD_DEFAULT, "objc_msgSend");
	selector = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "sel_registerName");
	if (set != NULL && msg_send != NULL && selector != NULL) {
		previous_handler = set(uncaught);
	}
}
