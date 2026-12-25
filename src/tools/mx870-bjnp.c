/*
 * mx870-bjnp - BJNP utility for the Canon MX870.
 *
 *   mx870-bjnp discover                     list BJNP printers on the LAN
 *   mx870-bjnp id HOST                      print the IEEE 1284 device ID
 *   mx870-bjnp send HOST FILE [TITLE]       send a prepared stream (FILE "-" = stdin)
 *   mx870-bjnp relay HOST [LISTEN_PORT]     forward raw TCP jobs (127.0.0.1:9870) to HOST
 *
 * The relay lets a CUPS queue print through BJNP with a plain socket:// URI:
 * third-party CUPS backends cannot be installed on the sealed macOS system volume.
 * It keeps a job until the printer can take it, so a printer that is off or has
 * lost its Wi-Fi delays the job instead of losing it.
 * HOST may be "address", "address:port" or "auto" (the MX870 found by BJNP
 * discovery, looked up again when it stops answering).
 */

#include "../libbjnp/bjnp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define KEEPALIVE_MS 5000 /* the CUPS socket backend gives up after 90 s of silence */
#define RETRY_S 3         /* pause between two attempts to reach the printer */

/*
 * Life signs to the CUPS backend while a job waits or prints. The backend stays
 * connected until we close, so CUPS shows the job as printing until the printer
 * really has it; it ignores the bytes. A failed write means the job was canceled.
 */
typedef struct {
  pthread_t thread;
  int fd;
  int stop[2];
  atomic_int gone;
} keepalive_t;

static void *keepalive_main(void *arg)
{
  keepalive_t *k = arg;
  struct pollfd p = {k->stop[0], POLLIN, 0};
  int n;

  while ((n = poll(&p, 1, KEEPALIVE_MS)) == 0 || (n < 0 && errno == EINTR)) {
    /* Never block: a client that does not read is still alive. */
    if (n == 0 && send(k->fd, "", 1, MSG_DONTWAIT) < 0 && errno != EAGAIN && errno != EINTR &&
        errno != ENOBUFS) {
      k->gone = 1;
      break;
    }
  }
  return NULL;
}

static int keepalive_start(keepalive_t *k, int fd)
{
  k->fd = fd;
  k->gone = 0;
  if (pipe(k->stop))
    return -1;
  if (pthread_create(&k->thread, NULL, keepalive_main, k)) {
    close(k->stop[0]);
    close(k->stop[1]);
    return -1;
  }
  return 0;
}

static void keepalive_stop(keepalive_t *k)
{
  close(k->stop[1]); /* wakes up poll() */
  pthread_join(k->thread, NULL);
  close(k->stop[0]);
}

static const char *user_name(void)
{
  struct passwd *pw = getpwuid(getuid());

  return pw ? pw->pw_name : "mx870";
}

/* Open a job, waiting for the printer as long as the client does. NULL if it left. */
static bjnp_job_t *open_when_ready(const char *host, const char *title, keepalive_t *k)
{
  char err[256];
  int waiting = 0;

  while (!k->gone) {
    bjnp_job_t *job = bjnp_job_open(host, user_name(), title, err, sizeof(err));

    if (job) {
      if (waiting)
        fprintf(stderr, "mx870-bjnp: printer found, sending the job\n");
      if (!k->gone)
        return job;
      bjnp_job_close(job);
      break;
    }
    if (!waiting++)
      fprintf(stderr, "mx870-bjnp: %s; the job waits for the printer\n", err);
    sleep(RETRY_S);
  }
  fprintf(stderr, "mx870-bjnp: job canceled before the printer was ready\n");
  return NULL;
}

/* Stream fd to an open BJNP job and close it. Returns 0 on success. */
static int forward(const char *host, int fd, bjnp_job_t *job)
{
  char buf[65536];
  ssize_t n;
  size_t total = 0;
  int rc = 0;

  while ((n = read(fd, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR)) {
    if (n < 0)
      continue;
    if (bjnp_job_write(job, buf, (size_t)n)) {
      fprintf(stderr, "mx870-bjnp: %s\n", bjnp_job_error(job));
      rc = -1;
      break;
    }
    total += (size_t)n;
  }
  if (n < 0)
    rc = -1;
  if (bjnp_job_close(job))
    fprintf(stderr, "mx870-bjnp: warning: close not acknowledged\n");
  fprintf(stderr, "mx870-bjnp: %s %zu bytes to %s\n", rc ? "aborted after" : "sent", total, host);
  return rc;
}

static int relay(const char *host, int port)
{
  struct sockaddr_in addr = {0};
  int srv = socket(AF_INET, SOCK_STREAM, 0), on = 1;

  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  if (srv < 0 || bind(srv, (struct sockaddr *)&addr, sizeof(addr)) || listen(srv, 4)) {
    perror("mx870-bjnp: relay");
    return 1;
  }
  signal(SIGPIPE, SIG_IGN);
  fprintf(stderr, "mx870-bjnp: relaying 127.0.0.1:%d -> %s (BJNP)\n", port, host);
  for (;;) {
    int c = accept(srv, NULL, NULL);
    keepalive_t k;
    bjnp_job_t *job;

    if (c < 0) {
      if (errno == EINTR)
        continue;
      perror("mx870-bjnp: accept");
      return 1;
    }
    /* One job at a time: the printer only takes one session anyway. */
    if (keepalive_start(&k, c)) {
      perror("mx870-bjnp: keepalive");
    } else {
      if ((job = open_when_ready(host, "CUPS job", &k)))
        forward(host, c, job);
      keepalive_stop(&k);
    }
    close(c);
  }
}

int main(int argc, char **argv)
{
  if (argc >= 2 && !strcmp(argv[1], "discover")) {
    bjnp_printer_t p[16];
    int n = bjnp_discover(p, 16, 2000);

    for (int i = 0; i < n; i++)
      printf("%s\t%s\n", p[i].host, p[i].device_id);
    if (n <= 0)
      fprintf(stderr, "mx870-bjnp: no BJNP printer answered\n");
    return n > 0 ? 0 : 1;
  }
  if (argc == 3 && !strcmp(argv[1], "id")) {
    char id[1024];

    if (bjnp_get_device_id(argv[2], id, sizeof(id), 2000)) {
      fprintf(stderr, "mx870-bjnp: no answer from %s\n", argv[2]);
      return 1;
    }
    puts(id);
    return 0;
  }
  if ((argc == 4 || argc == 5) && !strcmp(argv[1], "send")) {
    int fd = strcmp(argv[3], "-") ? open(argv[3], O_RDONLY) : 0;
    char err[256];
    bjnp_job_t *job;

    if (fd < 0) {
      perror(argv[3]);
      return 1;
    }
    if (!(job = bjnp_job_open(argv[2], user_name(), argc == 5 ? argv[4] : argv[3], err, sizeof(err)))) {
      fprintf(stderr, "mx870-bjnp: %s\n", err);
      return 1;
    }
    return forward(argv[2], fd, job) ? 1 : 0;
  }
  if ((argc == 3 || argc == 4) && !strcmp(argv[1], "relay"))
    return relay(argv[2], argc == 4 ? atoi(argv[3]) : 9870);

  fprintf(stderr,
          "usage: mx870-bjnp discover\n"
          "       mx870-bjnp id HOST|auto\n"
          "       mx870-bjnp send HOST FILE|- [TITLE]\n"
          "       mx870-bjnp relay HOST|auto [LISTEN_PORT]\n");
  return 2;
}
