/* neuron-midi: connect the original Neuron engine's MIDI to the host's MIDI ports.
 *
 *   neuron-midi -i IN_PIPE -o OUT_PIPE [-c MATCH | -n] [-f MIDI_CONF] [-a ACTIVITY_FILE]
 *
 * The engine runs in a 2002 chroot and talks ALSA 0.9 rawmidi to our stand-in libasound (shim/), which turns
 * it into two named pipes: OUT_PIPE carries the engine's MIDI out, IN_PIPE feeds its MIDI in. This program is
 * the host end. It shows up as one ALSA sequencer port, "Neuron", and copies MIDI between that port and the
 * pipes. The sequencer, not a single raw device, is what lets any number of interfaces and keyboards connect,
 * come and go while the engine runs (an unplug costs nothing), and be patched with aconnect or a GUI.
 *
 * Which ports get connected, separately for MIDI in (their output -> engine) and MIDI out (engine -> their
 * input):
 *   - default: every hardware MIDI port (e.g. the MOTU M4's 5-pin sockets, a USB keyboard), now and whenever
 *     one is plugged in later;
 *   - -c MATCH: only ports whose "client:port" name contains MATCH (any case); -n: none (patch by hand);
 *   - -f MIDI_CONF overrides either direction: lines "in=VALUE" / "out=VALUE", VALUE = all, none, or one
 *     port's exact "client:port" name. Written by the root helper (neuron-engine set-midi) for the dashboard's
 *     MIDI menus; SIGHUP re-reads it and rewires at once, with no engine restart.
 *
 * -a ACTIVITY_FILE: kept up to date (at most every 20 ms) with "IN_COUNT IN_LAST OUT_COUNT OUT_LAST", counts of
 * MIDI messages each way and the first 3 bytes of the latest one in hex, for the dashboard's activity lights.
 * Real-time messages (clock, active sensing) are passed on but not shown there: they never stop.
 *
 * Pipe rules, mirroring the shim's: nothing here waits on the engine. MIDI that arrives while the engine is
 * not reading is dropped rather than queued, so a restarted engine never gets a burst of stale notes.
 * Build: gcc -O2 -Wall -o neuron-midi neuron-midi.c -lasound   (needs libasound2-dev)
 */
#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { ALL, NONE, NAME, MATCH };
struct sel { int mode; char name[128]; };
enum { DIR_IN, DIR_OUT };

static snd_seq_t *seq;
static int me, port;                     /* our client id and port */
static struct sel sel[2];                /* [DIR_IN], [DIR_OUT] */
static struct sel sel_default;           /* from -c / -n, used where MIDI_CONF says nothing */
static const char *conf_path;            /* -f */
static const char *in_path;              /* we write, the engine reads */
static int in_fd = -1;
static volatile sig_atomic_t reload;

/* ---------------------------------------------------------------- activity file */
struct act { unsigned long n; unsigned char last[3]; int len; };
static struct act act[2];
static int act_fd = -1, act_dirty;
static long long act_written;            /* ms */

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void act_note(int dir, const unsigned char *b, long n)
{
	if (n <= 0 || b[0] >= 0xF8)          /* system real-time: not interesting to look at */
		return;
	act[dir].n++;
	act[dir].len = n > 3 ? 3 : (int)n;
	memcpy(act[dir].last, b, act[dir].len);
	act_dirty = 1;
}

static void act_hex(char *s, const struct act *a)
{
	int i;

	for (i = 0; i < a->len; i++)
		sprintf(s + 2 * i, "%02X", a->last[i]);
	if (!a->len)
		strcpy(s, "-");
}

/* Fixed-width line rewritten in place, so a reader never sees a half-old, half-new file of a different size. */
static void act_flush(void)
{
	char h0[8], h1[8], line[64];
	int k;

	if (act_fd < 0 || !act_dirty || now_ms() - act_written < 20)
		return;
	act_hex(h0, &act[DIR_IN]);
	act_hex(h1, &act[DIR_OUT]);
	k = snprintf(line, sizeof line, "%10lu %-6s %10lu %-6s\n", act[DIR_IN].n, h0, act[DIR_OUT].n, h1);
	if (pwrite(act_fd, line, k, 0) < 0) {
		close(act_fd);
		act_fd = -1;
	}
	act_dirty = 0;
	act_written = now_ms();
}

/* ---------------------------------------------------------------- port selection */
static void set_sel(struct sel *s, const char *v)
{
	if (!strcmp(v, "all"))
		s->mode = ALL;
	else if (!strcmp(v, "none"))
		s->mode = NONE;
	else {
		s->mode = NAME;
		snprintf(s->name, sizeof s->name, "%s", v);
	}
}

static void read_conf(void)
{
	char l[256];
	FILE *f;

	sel[DIR_IN] = sel[DIR_OUT] = sel_default;
	if (!conf_path || !(f = fopen(conf_path, "r")))
		return;
	while (fgets(l, sizeof l, f)) {
		l[strcspn(l, "\r\n")] = 0;
		if (!strncmp(l, "in=", 3))
			set_sel(&sel[DIR_IN], l + 3);
		else if (!strncmp(l, "out=", 4))
			set_sel(&sel[DIR_OUT], l + 4);
	}
	fclose(f);
}

/* Should this port be connected in this direction? Never ourselves, the system or Midi Through. */
static int wanted(snd_seq_client_info_t *ci, snd_seq_port_info_t *pi, int dir)
{
	int c = snd_seq_port_info_get_client(pi);
	const struct sel *s = &sel[dir];
	char name[160];

	if (c == me || c == SND_SEQ_CLIENT_SYSTEM)
		return 0;
	snprintf(name, sizeof name, "%s:%s", snd_seq_client_info_get_name(ci), snd_seq_port_info_get_name(pi));
	if (strstr(name, "Midi Through"))
		return 0;
	switch (s->mode) {
	case NONE:  return 0;
	case NAME:  return !strcmp(name, s->name);
	case MATCH: return strcasestr(name, s->name) != NULL;
	default:    return (snd_seq_port_info_get_type(pi) & SND_SEQ_PORT_TYPE_HARDWARE) != 0;
	}
}

/* Subscribe each direction the port allows and the selection wants. Already-connected (EBUSY) is fine. */
static void connect_port(snd_seq_client_info_t *ci, snd_seq_port_info_t *pi)
{
	int c = snd_seq_port_info_get_client(pi), p = snd_seq_port_info_get_port(pi);
	unsigned cap = snd_seq_port_info_get_capability(pi);
	int in = 0, out = 0;

	if ((cap & SND_SEQ_PORT_CAP_READ) && (cap & SND_SEQ_PORT_CAP_SUBS_READ) && wanted(ci, pi, DIR_IN))
		in = snd_seq_connect_from(seq, port, c, p) == 0;      /* their MIDI out -> engine */
	if ((cap & SND_SEQ_PORT_CAP_WRITE) && (cap & SND_SEQ_PORT_CAP_SUBS_WRITE) && wanted(ci, pi, DIR_OUT))
		out = snd_seq_connect_to(seq, port, c, p) == 0;       /* engine -> their MIDI in */
	if (in || out)
		fprintf(stderr, "neuron-midi: connected %s %d:%d %s:%s\n", in && out ? "in+out" : in ? "in" : "out",
			c, p, snd_seq_client_info_get_name(ci), snd_seq_port_info_get_name(pi));
}

static int port_info(int c, int p, snd_seq_client_info_t *ci, snd_seq_port_info_t *pi)
{
	return snd_seq_get_any_client_info(seq, c, ci) == 0 && snd_seq_get_any_port_info(seq, c, p, pi) == 0;
}

static void connect_one(int c, int p)
{
	snd_seq_client_info_t *ci;
	snd_seq_port_info_t *pi;

	snd_seq_client_info_alloca(&ci);
	snd_seq_port_info_alloca(&pi);
	if (port_info(c, p, ci, pi))
		connect_port(ci, pi);
}

static void connect_all(void)
{
	snd_seq_client_info_t *ci;
	snd_seq_port_info_t *pi;

	snd_seq_client_info_alloca(&ci);
	snd_seq_port_info_alloca(&pi);
	snd_seq_client_info_set_client(ci, -1);
	while (snd_seq_query_next_client(seq, ci) >= 0) {
		snd_seq_port_info_set_client(pi, snd_seq_client_info_get_client(ci));
		snd_seq_port_info_set_port(pi, -1);
		while (snd_seq_query_next_port(seq, pi) >= 0)
			connect_port(ci, pi);
	}
}

/* After a selection change: drop hardware connections the new selection no longer wants. Connections to
   software clients are left alone: those were patched by hand (aconnect, a GUI) and aren't ours to undo. */
static void disconnect_unwanted(void)
{
	snd_seq_query_subscribe_t *q;
	snd_seq_client_info_t *ci;
	snd_seq_port_info_t *pi;
	snd_seq_addr_t root = { .client = me, .port = port }, a[64];
	int type, n, i, dir;

	snd_seq_query_subscribe_alloca(&q);
	snd_seq_client_info_alloca(&ci);
	snd_seq_port_info_alloca(&pi);
	for (type = SND_SEQ_QUERY_SUBS_READ; type <= SND_SEQ_QUERY_SUBS_WRITE; type++) {
		/* READ: ports reading from us = our MIDI out; WRITE: ports writing to us = our MIDI in */
		dir = type == SND_SEQ_QUERY_SUBS_READ ? DIR_OUT : DIR_IN;
		snd_seq_query_subscribe_set_root(q, &root);
		snd_seq_query_subscribe_set_type(q, type);
		snd_seq_query_subscribe_set_index(q, 0);
		for (n = 0; n < 64 && snd_seq_query_port_subscribers(seq, q) == 0; n++) {   /* collect, then change */
			a[n] = *snd_seq_query_subscribe_get_addr(q);
			snd_seq_query_subscribe_set_index(q, snd_seq_query_subscribe_get_index(q) + 1);
		}
		for (i = 0; i < n; i++) {
			if (!port_info(a[i].client, a[i].port, ci, pi) ||
			    snd_seq_client_info_get_type(ci) != SND_SEQ_KERNEL_CLIENT || wanted(ci, pi, dir))
				continue;
			if (dir == DIR_OUT)
				snd_seq_disconnect_to(seq, port, a[i].client, a[i].port);
			else
				snd_seq_disconnect_from(seq, port, a[i].client, a[i].port);
			fprintf(stderr, "neuron-midi: disconnected %s %d:%d\n", dir == DIR_IN ? "in" : "out",
				a[i].client, a[i].port);
		}
	}
}

static void on_hup(int s)
{
	(void)s;
	reload = 1;
}

/* ---------------------------------------------------------------- MIDI both ways */
/* Bytes for the engine. Open on demand; ENXIO = the engine is not reading right now, so drop. */
static void to_engine(const unsigned char *b, long n)
{
	if (n <= 0)
		return;
	act_note(DIR_IN, b, n);
	if (in_fd < 0)
		in_fd = open(in_path, O_WRONLY | O_NONBLOCK);
	if (in_fd < 0)
		return;
	if (write(in_fd, b, n) < 0 && errno != EAGAIN) {          /* EPIPE: engine went away; reopen next time */
		close(in_fd);
		in_fd = -1;
	}
}

static void from_seq(snd_midi_event_t *dec)
{
	snd_seq_event_t *ev;
	static unsigned char buf[4096];

	while (snd_seq_event_input(seq, &ev) >= 0 && ev) {
		if (ev->source.client == SND_SEQ_CLIENT_SYSTEM) {   /* announcements: a port appeared */
			if (ev->type == SND_SEQ_EVENT_PORT_START)
				connect_one(ev->data.addr.client, ev->data.addr.port);
			continue;
		}
		if (ev->type == SND_SEQ_EVENT_SYSEX) {              /* may be longer than buf: pass it through whole */
			to_engine(ev->data.ext.ptr, ev->data.ext.len);
			continue;
		}
		to_engine(buf, snd_midi_event_decode(dec, buf, sizeof buf, ev));
	}
}

static void from_engine(int fd, snd_midi_event_t *enc, snd_midi_event_t *show)
{
	unsigned char b[256], m[16];
	snd_seq_event_t ev;
	long n, i;

	while ((n = read(fd, b, sizeof b)) > 0)
		for (i = 0; i < n; i++) {
			if (snd_midi_event_encode_byte(enc, b[i], &ev) != 1)
				continue;                                   /* message not complete yet */
			act_note(DIR_OUT, m, snd_midi_event_decode(show, m, sizeof m, &ev));
			snd_seq_ev_set_source(&ev, port);
			snd_seq_ev_set_subs(&ev);
			snd_seq_ev_set_direct(&ev);
			snd_seq_event_output_direct(seq, &ev);
		}
}

static int usage(void)
{
	fprintf(stderr, "usage: neuron-midi -i IN_PIPE -o OUT_PIPE [-c MATCH | -n] [-f MIDI_CONF] [-a ACTIVITY_FILE]\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *out_path = NULL, *act_path = NULL;
	snd_midi_event_t *enc, *dec, *show;
	struct pollfd pf[16];
	struct sigaction sa = { .sa_handler = on_hup };   /* no SA_RESTART: SIGHUP wakes poll() */
	struct stat st;
	int opt, np, out_fd;

	while ((opt = getopt(argc, argv, "i:o:c:nf:a:")) != -1)
		switch (opt) {
		case 'i': in_path = optarg; break;
		case 'o': out_path = optarg; break;
		case 'c': sel_default.mode = MATCH; snprintf(sel_default.name, sizeof sel_default.name, "%s", optarg); break;
		case 'n': sel_default.mode = NONE; break;
		case 'f': conf_path = optarg; break;
		case 'a': act_path = optarg; break;
		default: return usage();
		}
	if (!in_path || !out_path)
		return usage();
	signal(SIGPIPE, SIG_IGN);
	sigaction(SIGHUP, &sa, NULL);
	read_conf();

	/* O_RDWR keeps a writer on our own pipe, so it never reports end-of-file (and poll never spins) while
	   the engine is stopped; Linux allows this on a FIFO. */
	out_fd = open(out_path, O_RDWR | O_NONBLOCK);
	if (out_fd < 0) {
		fprintf(stderr, "neuron-midi: %s: %s\n", out_path, strerror(errno));
		return 1;
	}
	/* The activity file sits in a folder the engine's user can write: open only an existing plain file the
	   launcher made, never through a link. */
	if (act_path) {
		act_fd = open(act_path, O_WRONLY | O_NOFOLLOW);
		if (act_fd >= 0 && (fstat(act_fd, &st) < 0 || !S_ISREG(st.st_mode))) {
			close(act_fd);
			act_fd = -1;
		}
		act_dirty = 1;                                  /* write the zero line now: the bridge is up */
	}
	if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0) {
		fprintf(stderr, "neuron-midi: no ALSA sequencer (is snd-seq loaded?)\n");
		return 1;
	}
	snd_seq_set_client_name(seq, "Neuron");
	me = snd_seq_client_id(seq);
	port = snd_seq_create_simple_port(seq, "Neuron",
		SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ | SND_SEQ_PORT_CAP_WRITE |
		SND_SEQ_PORT_CAP_SUBS_WRITE | SND_SEQ_PORT_CAP_DUPLEX,
		SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
	if (port < 0 || snd_midi_event_new(1024, &enc) < 0 || snd_midi_event_new(1024, &dec) < 0 ||
	    snd_midi_event_new(16, &show) < 0) {
		fprintf(stderr, "neuron-midi: cannot create the sequencer port\n");
		return 1;
	}
	snd_midi_event_no_status(dec, 1);       /* send every message whole: no running status into the engine */
	snd_midi_event_no_status(show, 1);
	snd_seq_connect_from(seq, port, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
	connect_all();
	fprintf(stderr, "neuron-midi: port %d:%d ready\n", me, port);

	pf[0].fd = out_fd;
	pf[0].events = POLLIN;
	np = 1 + snd_seq_poll_descriptors(seq, pf + 1, 15, POLLIN);
	for (;;) {
		act_flush();
		if (reload) {
			reload = 0;
			read_conf();
			disconnect_unwanted();
			connect_all();
		}
		if (poll(pf, np, act_dirty ? 20 : -1) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (pf[0].revents & POLLIN)
			from_engine(out_fd, enc, show);
		from_seq(dec);
	}
}
