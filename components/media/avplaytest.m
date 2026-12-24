/*
 * avplaytest: why does Safari's AVPlayer never start playing audio here? A command-line test, built into the image by
 * darwin/userland/root26-darwin.sh with AVPLAYTEST=1 and started once by the launchd job com.hakios.avplaytest, about 90 s after boot.
 *
 *   avplaytest [DELAY_SECONDS]      the driver: waits DELAY, then runs the cases one after another, each in a child process of
 *                                   its own (this program again: "avplaytest --case N"), so that a case that hangs or crashes
 *                                   takes nothing else down; a child that is not done after 32 s (42 s for cases 7, 8 and 12) is killed
 *   avplaytest --serve PORT         only the web server of the cases, on 127.0.0.1:PORT, until killed: SHARE_DIR for Safari (a page the
 *                                   image was given with AVPLAYTEST_FILES)
 *   avplaytest --case N             one case, at most 20 s (30 s for cases 7, 8 and 12; the alarm is 26 s, or 36 s for 7, 8 and 12)
 *
 * The cases (the sound: the 6 s stereo 44.1 kHz AAC tone, 440 Hz at -53 dBFS, /hakios/share/avplaytest.m4a):
 *   1  AVAudioSession Playback, routeSharingPolicy Default (0), AVPlayer, file:// URL
 *   2  the same, over http://127.0.0.1:PORT/ (a server in the process: Range requests, each logged)
 *   3  Playback with routeSharingPolicy LongFormAudio (1), file URL
 *   4  LongFormAudio, http URL
 *   5  control: AVAudioPlayer on the file (no mediaplaybackd)
 *   6  as 1, but as the mobile user (uid 501, gid 501, HOME=/var/mobile, TMPDIR=/var/mobile/tmp, USER=mobile)
 *   7  as mobile, Playback with routeSharingPolicy LongFormAudio (1), AVPlayer on Apple's public HLS sample over https
 *      (network: volume 0.003, about -50 dB)
 *   8  as root, Playback with routeSharingPolicy Default (0), the same https HLS sample (volume 0.003)
 *   9  as mobile, Playback with routeSharingPolicy LongFormAudio (1), AVPlayer on http://127.0.0.1:PORT/hls-aac/index.m3u8:
 *      an HLS VOD playlist of AAC in MPEG-TS, 2 s segments (components/media/hls/hls-aac/)
 *  10  the same with packed MP3 segments: /hls-mp3/index.m3u8 (components/media/hls/hls-mp3/)
 *  11  as mobile, LongFormAudio (1), AVPlayer on a progressive MP3 over http://127.0.0.1:PORT/tone.mp3
 *      (cases 9-11: 20 s each; the local server serves every file under /hakios/share/avplaytest/, with its Content-Type)
 *  12  as mobile, LongFormAudio (1), AVPlayer on a progressive MP3 over https, MP3_URL (https://download.samplelib.com/mp3/sample-15s.mp3)
 *      (network: volume 0.003, 30 s; the last case, after 11)
 *
 * The driver waits for the internet before case 7: a DNS lookup and a TCP connect to port 443 of devstreaming-cdn.apple.com
 * every 2 s, for AVPLAYTEST_NET_WAIT s (300 by default). Then 7, 8 and 12 run whether or not it is reachable.
 *
 * Every line is on /dev/console, "hakios: avplaytest: T ms [pid] case N: ...", T the uptime in ms (the clock of the kernel's
 * lines and of the media tracer). Per case: setActive's duration, the item's status and error, timeControlStatus and
 * reasonForWaitingToPlay when they change, loadedTimeRanges, currentTime (the decisive "played N s"), the error log and the
 * access log, and one line "case N: played X.X s / stuck at status ... / error ...". Cases 7, 8 and 12 also log the loaded
 * ranges' sum every beat and the access and error log events as they appear (host only for the URIs).
 * The sound is never louder than -50 dBFS. Everything waits with a timeout.
 */
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <mach-o/dyld.h>
#import <netinet/in.h>
#import <arpa/inet.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/wait.h>
#import <signal.h>
#import <spawn.h>
#import <fcntl.h>
#import <unistd.h>
#import <pthread.h>
#import <netdb.h>
#import <errno.h>
#import <string.h>
#import <stdlib.h>
#import <sys/time.h>
#import <sys/select.h>

extern char **environ;

#define SOUND_PATH "/hakios/share/avplaytest.m4a"
#define SHARE_DIR "/hakios/share/avplaytest" /* the HLS playlists and segments, tone.mp3 (cases 9-11) */
#define CASE_SECS 20.0
#define STREAM_SECS 30.0 /* cases 7 and 8 */
#define STREAM_VOLUME 0.003 /* about -50 dB: the network sound is never louder than the file's */
#define STREAM_URL "https://devstreaming-cdn.apple.com/videos/streaming/examples/img_bipbop_adv_example_fmp4/master.m3u8"
#define MP3_URL "https://download.samplelib.com/mp3/sample-15s.mp3" /* case 12 */
#define PLAYED_OK 4.0    /* seconds of currentTime that count as playing */
#define MOBILE_UID 501
#define MOBILE_GID 501

static int g_case;

enum { SRC_FILE, SRC_HTTP_LOCAL, SRC_HTTPS, SRC_HTTPS_MP3 };

/* the cases that stream over the network (7, 8 and 12) get more time, and their own alarm and driver kill */
static int
case_is_stream(int n)
{
	return n == 7 || n == 8 || n == 12;
}

/* ---- the console ---- */
static uint64_t
now_ms(void)
{
	return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000ull;
}

static void
say(const char *fmt, ...)
{
	static int fd = -2;
	char line[900];
	va_list ap;
	int head, n;

	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	}
	if (g_case > 0) {
		head = snprintf(line, sizeof line, "hakios: avplaytest: %llu ms [%d] case %d: ", (unsigned long long)now_ms(), getpid(), g_case);
	} else {
		head = snprintf(line, sizeof line, "hakios: avplaytest: %llu ms [%d] ", (unsigned long long)now_ms(), getpid());
	}
	va_start(ap, fmt);
	n = vsnprintf(line + head, sizeof line - (size_t)head - 2, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	n += head;
	if (n > (int)sizeof line - 2) {
		n = (int)sizeof line - 2;
	}
	line[n++] = '\n';
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
	} else {
		(void)write(2, line, (size_t)n);
	}
}

/* ---- the HTTP server: GET and HEAD with Range, every request logged ---- */
static int g_listen = -1;
static int g_port;
static volatile long g_http_reqs, g_http_bytes;

/* the Content-Type of a served file, by its extension */
static const char *
content_type(const char *path)
{
	const char *dot = strrchr(path, '.');

	if (dot == NULL) {
		return "application/octet-stream";
	}
	if (strcmp(dot, ".m3u8") == 0) {
		return "application/vnd.apple.mpegurl";
	}
	if (strcmp(dot, ".ts") == 0) {
		return "video/mp2t";
	}
	if (strcmp(dot, ".aac") == 0) {
		return "audio/aac";
	}
	if (strcmp(dot, ".mp3") == 0) {
		return "audio/mpeg";
	}
	if (strcmp(dot, ".m4a") == 0) {
		return "audio/mp4";
	}
	if (strcmp(dot, ".mp4") == 0) {
		return "video/mp4";
	}
	if (strcmp(dot, ".html") == 0) {
		return "text/html";
	}
	return "application/octet-stream";
}

/* the bytes of a URL path: /tone.m4a is the sound file (cases 2 and 4), any other path is a file under SHARE_DIR; nil if none */
static NSData *
share_file(const char *path)
{
	char clean[256], full[512];

	strlcpy(clean, path, sizeof clean);
	char *q = strchr(clean, '?');
	if (q != NULL) {
		*q = 0;
	}
	if (strcmp(clean, "/tone.m4a") == 0) {
		return [NSData dataWithContentsOfFile:@SOUND_PATH];
	}
	if (clean[0] != '/' || strstr(clean, "..") != NULL) {
		return nil;
	}
	snprintf(full, sizeof full, "%s%s", SHARE_DIR, clean);
	return [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:full]];
}

static void
http_serve(int c)
{
	char buf[4096];
	size_t have = 0;
	struct timeval tv = { 5, 0 };
	int one = 1;

	setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	for (;;) {
		char *end = NULL;
		while (have < sizeof buf - 1) {
			buf[have] = 0;
			if ((end = strstr(buf, "\r\n\r\n")) != NULL) {
				break;
			}
			ssize_t r = recv(c, buf + have, sizeof buf - 1 - have, 0);
			if (r <= 0) {
				return;
			}
			have += (size_t)r;
		}
		if (end == NULL) {
			return;
		}
		size_t reqlen = (size_t)(end - buf) + 4;
		char method[16] = "", path[256] = "";
		sscanf(buf, "%15s %255s", method, path);
		NSData *body = share_file(path);
		long long total = body != nil ? (long long)body.length : 0, a = 0, b = total - 1;
		int partial = 0;
		char *rh = strcasestr(buf, "\r\nrange:");
		char rangebuf[96] = "-";
		if (rh != NULL) {
			char *eol = strstr(rh + 2, "\r\n");
			size_t l = eol != NULL ? (size_t)(eol - (rh + 2)) : 0;
			if (l > 0 && l < sizeof rangebuf) {
				memcpy(rangebuf, rh + 2, l);
				rangebuf[l] = 0;
			}
			char *eq = strchr(rh, '=');
			if (eq != NULL) {
				long long x = -1, y = -1;
				char *dash = strchr(eq, '-');
				if (dash != NULL) {
					if (dash == eq + 1) {
						y = atoll(dash + 1);          /* bytes=-N: the last N */
						a = y >= total ? 0 : total - y;
					} else {
						x = atoll(eq + 1);
						a = x;
						if (dash[1] >= '0' && dash[1] <= '9') {
							b = atoll(dash + 1);
						}
					}
					if (b > total - 1) {
						b = total - 1;
					}
					partial = 1;
				}
			}
		}
		int is_head = strcmp(method, "HEAD") == 0;
		char hdr[512];
		int hl;
		long long len;
		if (body == nil) {
			hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
			send(c, hdr, (size_t)hl, 0);
			say("http: %s %s -> 404 (no such file under %s)", method, path, SHARE_DIR);
		} else if (partial && a > b) {
			hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lld\r\nContent-Length: 0\r\n\r\n", total);
			send(c, hdr, (size_t)hl, 0);
			say("http: %s %s Range[%s] -> 416 sent 0", method, path, rangebuf);
		} else {
			if (!partial) {
				a = 0;
				b = total - 1;
			}
			len = b - a + 1;
			hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 %s\r\nContent-Type: %s\r\nAccept-Ranges: bytes\r\nContent-Length: %lld\r\n",
			    partial ? "206 Partial Content" : "200 OK", content_type(path), len);
			if (partial) {
				hl += snprintf(hdr + hl, sizeof hdr - (size_t)hl, "Content-Range: bytes %lld-%lld/%lld\r\n", a, b, total);
			}
			hl += snprintf(hdr + hl, sizeof hdr - (size_t)hl, "Connection: keep-alive\r\n\r\n");
			long long sent = 0;
			if (send(c, hdr, (size_t)hl, 0) == hl && !is_head) {
				const char *p = (const char *)body.bytes + a;
				while (sent < len) {
					ssize_t w = send(c, p + sent, (size_t)(len - sent), 0);
					if (w <= 0) {
						break;
					}
					sent += w;
				}
			}
			g_http_reqs++;
			g_http_bytes += sent;
			say("http: %s %s Range[%s] -> %s bytes %lld-%lld/%lld sent %lld%s", method, path, rangebuf, partial ? "206" : "200", a, b,
			    total, sent, (!is_head && sent < len) ? " (cut short)" : "");
		}
		memmove(buf, buf + reqlen, have - reqlen);
		have -= reqlen;
	}
}

static void *
http_conn(void *arg)
{
	int c = (int)(intptr_t)arg;
	http_serve(c);
	close(c);
	return NULL;
}

static void *
http_accept(void *arg)
{
	(void)arg;
	for (;;) {
		int c = accept(g_listen, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR) {
				continue;
			}
			return NULL;
		}
		pthread_t t;
		if (pthread_create(&t, NULL, http_conn, (void *)(intptr_t)c) == 0) {
			pthread_detach(t);
		} else {
			close(c);
		}
	}
}

static int
http_start(int port)
{
	struct sockaddr_in sa = { .sin_len = sizeof sa, .sin_family = AF_INET };
	socklen_t sl = sizeof sa;
	pthread_t t;

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons((uint16_t)port);    /* (0: any) */
	g_listen = socket(AF_INET, SOCK_STREAM, 0);
	if (g_listen < 0 || bind(g_listen, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(g_listen, 8) != 0 ||
	    getsockname(g_listen, (struct sockaddr *)&sa, &sl) != 0) {
		say("http: server did not start: errno %d", errno);
		return -1;
	}
	g_port = ntohs(sa.sin_port);
	if (pthread_create(&t, NULL, http_accept, NULL) != 0) {
		return -1;
	}
	pthread_detach(t);
	return 0;
}

/* ---- the case ---- */
static const char *
tcs_name(AVPlayerTimeControlStatus s)
{
	switch (s) {
	case AVPlayerTimeControlStatusPaused: return "0 Paused";
	case AVPlayerTimeControlStatusWaitingToPlayAtSpecifiedRate: return "1 WaitingToPlayAtSpecifiedRate";
	case AVPlayerTimeControlStatusPlaying: return "2 Playing";
	}
	return "?";
}

static double
ranges_sum(AVPlayerItem *item, NSString **desc)
{
	double sum = 0;
	NSMutableString *d = [NSMutableString string];
	for (NSValue *v in item.loadedTimeRanges) {
		CMTimeRange r = v.CMTimeRangeValue;
		sum += CMTimeGetSeconds(r.duration);
		[d appendFormat:@"[%.2f+%.2f]", CMTimeGetSeconds(r.start), CMTimeGetSeconds(r.duration)];
	}
	*desc = d;
	return sum;
}

static NSString *
errstr(NSError *e)
{
	if (e == nil) {
		return @"none";
	}
	NSError *u = e.userInfo[NSUnderlyingErrorKey];
	return [NSString stringWithFormat:@"%@ %ld \"%@\"%@", e.domain, (long)e.code, e.localizedDescription,
	    u ? [NSString stringWithFormat:@" <- %@ %ld", u.domain, (long)u.code] : @""];
}

static char g_summary[600];
static volatile int g_done;

static void
finish(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_summary, sizeof g_summary, fmt, ap);
	va_end(ap);
	say("%s", g_summary);
}

/* AVAudioSession on a worker thread, so that a call that never returns is a timeout and not a hang */
static BOOL
session_activate(int policy)
{
	AVAudioSession *s = [AVAudioSession sharedInstance];
	NSError *e = nil;
	uint64_t t0 = now_ms();
	BOOL ok = [s setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeDefault
	        routeSharingPolicy:(AVAudioSessionRouteSharingPolicy)policy options:0 error:&e];
	say("session: setCategory Playback routeSharingPolicy %d -> %d in %llu ms, error %s", policy, ok, (unsigned long long)(now_ms() - t0),
	    errstr(e).UTF8String);
	e = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	__block BOOL aok = NO;
	__block NSError *aerr = nil;
	__block uint64_t took = 0;
	t0 = now_ms();
	say("session: setActive:YES entry");
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSError *e2 = nil;
		aok = [s setActive:YES error:&e2];
		aerr = e2;
		took = now_ms() - t0;
		dispatch_semaphore_signal(sem);
	});
	if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) != 0) {
		say("session: setActive:YES STILL BLOCKED after 15000 ms (going on without it)");
		return NO;
	}
	say("session: setActive:YES took %llu ms -> %d, error %s (category %s policy %ld, otherAudioPlaying %d)", (unsigned long long)took, aok,
	    errstr(aerr).UTF8String, s.category.UTF8String, (long)s.routeSharingPolicy, s.otherAudioPlaying);
	return aok;
}

static void
dump_logs(AVPlayerItem *item)
{
	AVPlayerItemErrorLog *el = item.errorLog;
	AVPlayerItemAccessLog *al = item.accessLog;
	say("errorLog: %lu events", (unsigned long)el.events.count);
	for (AVPlayerItemErrorLogEvent *ev in el.events) {
		NSString *uri = ev.URI;
		NSURL *u = uri ? [NSURL URLWithString:uri] : nil;
		say("errorLog: status %ld domain %s comment \"%s\" server %s uri-scheme %s", (long)ev.errorStatusCode, ev.errorDomain.UTF8String,
		    ev.errorComment.UTF8String, ev.serverAddress.UTF8String, u.scheme.UTF8String);
	}
	say("accessLog: %lu events", (unsigned long)al.events.count);
	for (AVPlayerItemAccessLogEvent *ev in al.events) {
		say("accessLog: bytes %lld media-requests %ld stalls %ld startup %.3f s indicatedBitrate %.0f observedBitrate %.0f watched %.2f s "
		    "playbackType %s server-changes %ld segments-downloaded %.2f s",
		    ev.numberOfBytesTransferred, (long)ev.numberOfMediaRequests, (long)ev.numberOfStalls, ev.startupTime, ev.indicatedBitrate,
		    ev.observedBitrate, ev.durationWatched, ev.playbackType.UTF8String, (long)ev.numberOfServerAddressChanges,
		    ev.segmentsDownloadedDuration);
	}
}

/* the log events of an item from index *al_seen and *el_seen on, each once (cases 7 and 8 print them as they come) */
static void
log_new_events(AVPlayerItem *item, NSUInteger *al_seen, NSUInteger *el_seen)
{
	AVPlayerItemErrorLog *el = item.errorLog;
	AVPlayerItemAccessLog *al = item.accessLog;
	NSArray *ees = el.events;
	NSArray *aes = al.events;
	for (; *el_seen < ees.count; (*el_seen)++) {
		AVPlayerItemErrorLogEvent *ev = ees[*el_seen];
		NSString *host = ev.URI ? [NSURL URLWithString:ev.URI].host : nil;
		say("errorLog: domain %s code %ld comment \"%s\" host %s", ev.errorDomain.UTF8String, (long)ev.errorStatusCode,
		    ev.errorComment.UTF8String, host.UTF8String ?: "none");
	}
	for (; *al_seen < aes.count; (*al_seen)++) {
		AVPlayerItemAccessLogEvent *ev = aes[*al_seen];
		NSString *host = ev.URI ? [NSURL URLWithString:ev.URI].host : nil;
		say("accessLog: bytes %lld stalls %ld indicatedBitrate %.0f observedBitrate %.0f host %s", ev.numberOfBytesTransferred,
		    (long)ev.numberOfStalls, ev.indicatedBitrate, ev.observedBitrate, host.UTF8String ?: "none");
	}
}

/* as the mobile user (uid and gid 501), with its HOME and TMPDIR; as root when the switch fails. Logs the ids after it. */
static void
drop_to_mobile(void)
{
	/* made as root, so that the mobile user can write there; errors ignored */
	if (mkdir("/var/mobile/tmp", 0755) == 0) {
		(void)chown("/var/mobile/tmp", MOBILE_UID, MOBILE_GID);
	}
	if (setgid(MOBILE_GID) != 0) {
		say("drop: setgid(%d) failed: errno %d (going on as uid %d gid %d)", MOBILE_GID, errno, getuid(), getgid());
		return;
	}
	if (setuid(MOBILE_UID) != 0) {
		say("drop: setuid(%d) failed: errno %d (going on as uid %d gid %d)", MOBILE_UID, errno, getuid(), getgid());
		return;
	}
	setenv("HOME", "/var/mobile", 1);
	setenv("TMPDIR", "/var/mobile/tmp", 1);
	setenv("USER", "mobile", 1);
	say("drop: now uid %d gid %d (euid %d egid %d) HOME %s TMPDIR %s USER %s", getuid(), getgid(), geteuid(), getegid(), getenv("HOME"),
	    getenv("TMPDIR"), getenv("USER"));
}

static void
run_avplayer(int policy, int src, double secs, const char *path)
{
	NSURL *url;
	uint64_t t_start = now_ms();
	double deadline = secs;
	BOOL act = session_activate(policy);
	BOOL stream = src == SRC_HTTPS || src == SRC_HTTPS_MP3;
	BOOL http = src == SRC_HTTP_LOCAL;
	NSUInteger al_seen = 0, el_seen = 0;

	if (http) {
		if (http_start(0) != 0) {
			finish("error: no http server");
			return;
		}
		url = [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%d%@", g_port, [NSString stringWithUTF8String:path]]];
	} else if (stream) {
		url = [NSURL URLWithString:[NSString stringWithUTF8String:(src == SRC_HTTPS_MP3 ? MP3_URL : STREAM_URL)]];
	} else {
		url = [NSURL fileURLWithPath:@SOUND_PATH];
	}
	say("url scheme %s host %s, activation %s", url.scheme.UTF8String, url.host.UTF8String ?: "none", act ? "ok" : "FAILED/blocked");
	AVPlayerItem *item = [AVPlayerItem playerItemWithURL:url];
	AVPlayer *player = [AVPlayer playerWithPlayerItem:item];
	say("player created: automaticallyWaitsToMinimizeStalling %d", player.automaticallyWaitsToMinimizeStalling);
	if (stream) {
		player.volume = STREAM_VOLUME;
		say("volume %.3f (about -50 dB: network sound)", player.volume);
	}

	AVPlayerItemStatus last_status = (AVPlayerItemStatus)-1;
	AVPlayerTimeControlStatus last_tcs = (AVPlayerTimeControlStatus)-1;
	NSString *last_reason = @"?";
	NSString *last_ranges = @"?";
	BOOL rate_set = NO;
	double played = 0, last_ct = -1;
	uint64_t last_adv = now_ms(), last_beat = 0, status_ready_at = 0;
	BOOL ended = NO, stopped_playing = NO;
	NSError *item_err = nil;

	while ((now_ms() - t_start) / 1000.0 < deadline) {
		@autoreleasepool {
			AVPlayerItemStatus st = item.status;
			if (st != last_status) {
				item_err = item.error;
				say("item status %ld error %s duration %.2f s", (long)st, errstr(item_err).UTF8String, CMTimeGetSeconds(item.duration));
				last_status = st;
				if (st == AVPlayerItemStatusReadyToPlay) {
					status_ready_at = now_ms();
				}
				if (st == AVPlayerItemStatusFailed) {
					break;
				}
			}
			if (st == AVPlayerItemStatusReadyToPlay && !rate_set) {
				say("setRate:1 (item ready, as Safari does)");
				[player setRate:1.0];
				rate_set = YES;
			}
			AVPlayerTimeControlStatus tcs = player.timeControlStatus;
			NSString *reason = player.reasonForWaitingToPlay ?: @"none";
			if (tcs != last_tcs || ![reason isEqualToString:last_reason]) {
				say("timeControlStatus %s reasonForWaitingToPlay %s rate %.2f", tcs_name(tcs), reason.UTF8String, player.rate);
				last_tcs = tcs;
				last_reason = reason;
			}
			NSString *rd;
			double sum = ranges_sum(item, &rd);
			if (![rd isEqualToString:last_ranges]) {
				say("loadedTimeRanges %s sum %.2f s keepUp %d bufferEmpty %d bufferFull %d", rd.UTF8String, sum, item.playbackLikelyToKeepUp,
				    item.playbackBufferEmpty, item.playbackBufferFull);
				last_ranges = rd;
			}
			double ct = CMTimeGetSeconds(player.currentTime);
			if (!isfinite(ct)) {
				ct = 0;
			}
			if (ct > last_ct + 0.001) {
				last_adv = now_ms();
				if (rate_set && ct > played) {
					played = ct;
				}
			}
			last_ct = ct;
			uint64_t now = now_ms();
			if (now - last_beat >= 2000) {
				last_beat = now;
				say("beat: t+%.1f s status %ld tcs %s currentTime %.2f s (played %.2f) loaded %.2f s%s", (now - t_start) / 1000.0, (long)st,
				    tcs_name(tcs), ct, played, sum, rate_set ? "" : " (rate not set)");
				if (stream) {
					say("loadedTimeRanges sum %.2f s (beat)", sum);
					log_new_events(item, &al_seen, &el_seen);
				}
			}
			if (rate_set && ct >= PLAYED_OK) {
				break;
			}
			if (rate_set && tcs == AVPlayerTimeControlStatusPaused && rate_set && last_adv + 1500 < now && played > 0.2 && player.rate == 0) {
				stopped_playing = YES;     /* ran to the end (rate falls to 0 at the end of the item) */
				ended = YES;
				break;
			}
			(void)status_ready_at;
		}
		[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.2]];
	}
	(void)stopped_playing;
	if (stream) {
		log_new_events(item, &al_seen, &el_seen);
		say("accessLog: %lu events, errorLog: %lu events (all printed above)", (unsigned long)item.accessLog.events.count,
		    (unsigned long)item.errorLog.events.count);
	} else {
		dump_logs(item);
	}
	if (http) {
		say("http totals: %ld requests, %ld bytes sent", g_http_reqs, g_http_bytes);
	}
	AVPlayerItemStatus st = item.status;
	AVPlayerTimeControlStatus tcs = player.timeControlStatus;
	NSString *reason = player.reasonForWaitingToPlay ?: @"none";
	NSString *http_note = http ? [NSString stringWithFormat:@" (http: %ld requests, %ld bytes)", g_http_reqs, g_http_bytes] : @"";
	double ct = CMTimeGetSeconds(player.currentTime);
	if (!isfinite(ct)) {
		ct = 0;
	}
	if (st == AVPlayerItemStatusFailed) {
		finish("error / item failed: %s, played %.1f s%s", errstr(item.error).UTF8String, played, http_note.UTF8String);
	} else if (played >= PLAYED_OK || (ended && played > 1.0)) {
		finish("played %.1f s (status %ld, tcs %s, setActive %s)%s", played, (long)st, tcs_name(tcs), act ? "ok" : "blocked",
		    http_note.UTF8String);
	} else {
		finish("stuck at status %ld, tcs %s, reason %s, played %.1f s (currentTime %.2f, setActive %s, error %s)%s", (long)st,
		    tcs_name(tcs), reason.UTF8String, played, ct, act ? "ok" : "blocked", errstr(item.error).UTF8String, http_note.UTF8String);
	}
	[player pause];
	[player replaceCurrentItemWithPlayerItem:nil];
	[[AVAudioSession sharedInstance] setActive:NO error:nil];
}

static void
run_avaudioplayer(void)
{
	BOOL act = session_activate(0);
	NSError *e = nil;
	AVAudioPlayer *p = [[AVAudioPlayer alloc] initWithContentsOfURL:[NSURL fileURLWithPath:@SOUND_PATH] error:&e];
	if (p == nil) {
		finish("error / AVAudioPlayer init: %s", errstr(e).UTF8String);
		return;
	}
	say("AVAudioPlayer: duration %.2f s channels %lu", p.duration, (unsigned long)p.numberOfChannels);
	BOOL pre = [p prepareToPlay];
	BOOL pl = [p play];
	say("prepareToPlay %d play %d (setActive %s)", pre, pl, act ? "ok" : "blocked");
	uint64_t t0 = now_ms();
	double played = 0;
	while ((now_ms() - t0) / 1000.0 < CASE_SECS && played < PLAYED_OK && (p.playing || now_ms() - t0 < 1500)) {
		if (p.currentTime > played) {
			played = p.currentTime;
		}
		if ((now_ms() - t0) % 2000 < 250) {
			say("beat: playing %d currentTime %.2f s", p.playing, p.currentTime);
		}
		[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.2]];
	}
	if (played >= PLAYED_OK || (played > 1.0 && !p.playing)) {
		finish("played %.1f s (AVAudioPlayer, setActive %s)", played, act ? "ok" : "blocked");
	} else {
		finish("stuck, played %.1f s (AVAudioPlayer playing %d, play returned %d, setActive %s)", played, p.playing, pl,
		    act ? "ok" : "blocked");
	}
	[p stop];
	[[AVAudioSession sharedInstance] setActive:NO error:nil];
}

static int g_alarm_secs = 26;

static void
hung(int sig)
{
	(void)sig;
	char m[160];
	int n = snprintf(m, sizeof m, "hakios: avplaytest: %llu ms [%d] case %d: HUNG: the case's own %d s alarm; nothing finished\n",
	    (unsigned long long)now_ms(), getpid(), g_case, g_alarm_secs);
	/* as the mobile user /dev/console may not open: then on stderr */
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd < 0) {
		fd = 2;
	}
	(void)write(fd, m, (size_t)n);
	_exit(4);
}

static int
run_case(int n)
{
	g_case = n;
	/* cases 7, 8 and 12 stream over the network: a longer alarm */
	g_alarm_secs = case_is_stream(n) ? 36 : 26;
	signal(SIGALRM, hung);
	alarm(g_alarm_secs);
	signal(SIGPIPE, SIG_IGN);
	say("start (pid %d uid %d gid %d)", getpid(), getuid(), getgid());
	if (n == 6 || n == 7 || n >= 9) {
		drop_to_mobile();
	}
	if (access(SOUND_PATH, R_OK) != 0) {
		finish("error / %s is not readable (errno %d)", SOUND_PATH, errno);
		return 2;
	}
	@try {
		switch (n) {
		case 1: run_avplayer(0, SRC_FILE, CASE_SECS, NULL); break;
		case 2: run_avplayer(0, SRC_HTTP_LOCAL, CASE_SECS, "/tone.m4a"); break;
		case 3: run_avplayer(1, SRC_FILE, CASE_SECS, NULL); break;
		case 4: run_avplayer(1, SRC_HTTP_LOCAL, CASE_SECS, "/tone.m4a"); break;
		case 5: run_avaudioplayer(); break;
		case 6: run_avplayer(0, SRC_FILE, CASE_SECS, NULL); break;
		case 7: run_avplayer(1, SRC_HTTPS, STREAM_SECS, NULL); break;
		case 8: run_avplayer(0, SRC_HTTPS, STREAM_SECS, NULL); break;
		case 9: run_avplayer(1, SRC_HTTP_LOCAL, CASE_SECS, "/hls-aac/index.m3u8"); break;
		case 10: run_avplayer(1, SRC_HTTP_LOCAL, CASE_SECS, "/hls-mp3/index.m3u8"); break;
		case 11: run_avplayer(1, SRC_HTTP_LOCAL, CASE_SECS, "/tone.mp3"); break;
		case 12: run_avplayer(1, SRC_HTTPS_MP3, STREAM_SECS, NULL); break;
		default: finish("error / no such case"); return 2;
		}
	} @catch (NSException *ex) {
		finish("error / exception %s: %s", ex.name.UTF8String, ex.reason.UTF8String);
		return 3;
	}
	return 0;
}

/* ---- the driver ---- */
#define NET_HOST "devstreaming-cdn.apple.com"
#define NET_PORT "443"
#define NET_CONNECT_SECS 3
#define NET_POLL_SECS 2

/* one probe: the host resolves, and a TCP connect to its port 443 completes within NET_CONNECT_SECS */
static int
net_probe(void)
{
	struct addrinfo hints, *res = NULL, *ai;
	int ok = 0;

	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(NET_HOST, NET_PORT, &hints, &res) != 0 || res == NULL) {
		return 0;
	}
	for (ai = res; ai != NULL && !ok; ai = ai->ai_next) {
		int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s < 0) {
			continue;
		}
		int fl = fcntl(s, F_GETFL, 0);
		(void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
		if (connect(s, ai->ai_addr, ai->ai_addrlen) == 0) {
			ok = 1;
		} else if (errno == EINPROGRESS) {
			fd_set wset;
			struct timeval tv = { NET_CONNECT_SECS, 0 };
			int err = 0;
			socklen_t el = sizeof err;

			FD_ZERO(&wset);
			FD_SET(s, &wset);
			if (select(s + 1, NULL, &wset, NULL, &tv) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) {
				ok = 1;
			}
		}
		close(s);
	}
	freeaddrinfo(res);
	return ok;
}

/* the driver, before case 7: probes every 2 s for AVPLAYTEST_NET_WAIT s (300 by default), then goes on either way */
static void
wait_for_internet(void)
{
	const char *env = getenv("AVPLAYTEST_NET_WAIT");
	long limit = 300;
	uint64_t t0 = now_ms();
	int up = net_probe();

	if (env != NULL && *env != 0) {
		limit = strtol(env, NULL, 10);
	}
	if (limit < 0) {
		limit = 0;
	}
	if (!up) {
		say("driver: waiting for the internet (up to %ld s)", limit);
		while (!up && (now_ms() - t0) / 1000 < (uint64_t)limit) {
			sleep(NET_POLL_SECS);
			up = net_probe();
		}
	}
	if (up) {
		say("driver: internet reachable after %.1f s", (now_ms() - t0) / 1000.0);
	} else {
		say("driver: no internet after %ld s, cases 7-8 run anyway", limit);
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc >= 3 && strcmp(argv[1], "--case") == 0) {
			return run_case(atoi(argv[2]));
		}
		if (argc >= 3 && strcmp(argv[1], "--serve") == 0) {
			signal(SIGPIPE, SIG_IGN);
			if (http_start(atoi(argv[2])) != 0) {
				return 1;
			}
			say("http: serving %s on 127.0.0.1:%d", SHARE_DIR, g_port);
			for (;;) {
				pause();
			}
		}
		int delay = argc >= 2 ? atoi(argv[1]) : 0;
		char exe[1024];
		uint32_t sz = sizeof exe;
		if (_NSGetExecutablePath(exe, &sz) != 0) {
			strlcpy(exe, "/hakios/bin/avplaytest", sizeof exe);
		}
		signal(SIGPIPE, SIG_IGN);
		say("driver: waiting %d s (uptime now %llu s)", delay, (unsigned long long)(now_ms() / 1000));
		for (int i = 0; i < delay; i++) {
			sleep(1);
		}
		say("driver: start, 12 cases, each in a process of its own, at most 32 s each (42 s for cases 7, 8 and 12)");
		int results[13] = { 0 };
		for (int n = 1; n <= 12; n++) {
			if (n == 7) {
				wait_for_internet();
			}
			int limit_ms = case_is_stream(n) ? 42000 : 32000;
			char num[8];
			snprintf(num, sizeof num, "%d", n);
			char *args[] = { exe, "--case", num, NULL };
			pid_t pid;
			int rc = posix_spawn(&pid, exe, NULL, NULL, args, environ);
			if (rc != 0) {
				say("driver: case %d: posix_spawn failed: %d", n, rc);
				results[n] = -1;
				continue;
			}
			int status = 0;
			uint64_t t0 = now_ms();
			pid_t w;
			while ((w = waitpid(pid, &status, WNOHANG)) == 0 && now_ms() - t0 < (uint64_t)limit_ms) {
				usleep(200000);
			}
			if (w == 0) {
				say("driver: case %d: not done after %d s, killed", n, limit_ms / 1000);
				kill(pid, SIGKILL);
				waitpid(pid, &status, 0);
				results[n] = -2;
			} else if (WIFSIGNALED(status)) {
				say("driver: case %d: child died on signal %d", n, WTERMSIG(status));
				results[n] = -3;
			} else {
				say("driver: case %d: child exit %d after %llu ms", n, WEXITSTATUS(status), (unsigned long long)(now_ms() - t0));
				results[n] = WEXITSTATUS(status);
			}
			sleep(2);
		}
		say("driver: all done");
	}
	return 0;
}
