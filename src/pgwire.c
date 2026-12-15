/* PostgreSQL's protocol, version 3.0, from the client's side (see
 * pgwire.h): startup with trust, password, md5 and SCRAM-SHA-256, TLS
 * when built with it, the simple query protocol with COPY both ways,
 * and CancelRequest. */
#define _POSIX_C_SOURCE 200809L
#include "pgwire.h"
#include "db.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef DSADB_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

/* From the library (digest.c): MD5, for the md5 password method. */
void db_md5_digest(const unsigned char *data, size_t size, unsigned char out[16]);

#define MESSAGE_LIMIT (1UL << 30)
#define PROTOCOL_3_0 196608UL
#define SSL_REQUEST 80877103UL
#define CANCEL_REQUEST 80877102UL

typedef struct parameter {
    char *name, *value;
    struct parameter *next;
} parameter_t;

struct pgwire {
    int fd;
    pgwire_params_t params;
    volatile sig_atomic_t *interrupt;
    int cancel_sent;
    long pid;
    unsigned char key[256];
    size_t key_length;
    int status;
    parameter_t *parameters;
    unsigned char *in;              /* What was read: messages from in_start to in_used. */
    size_t in_start, in_used, in_capacity;
    unsigned char *out;             /* What is to be sent. */
    size_t out_used, out_capacity;
    int out_failed;
    struct sockaddr_storage address; /* For cancel requests. */
    socklen_t address_length;
    char *scratch;                  /* A row's values, each NUL-terminated. */
    size_t scratch_capacity;
    const char **values;
    size_t *lengths;
    size_t value_capacity;
#ifdef DSADB_TLS
    SSL_CTX *ctx;
    SSL *ssl;
    char tls_name[160];
#endif
};

static void fail(char *error, size_t room, const char *text)
{
    if (!room) return;
    sprintf(error, "%.*s", (int)(room - 1), text);
}

static unsigned long get32(const unsigned char *p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3];
}

static int get16(const unsigned char *p)
{
    int v;
    v = (p[0] << 8) | p[1];
    return v & 0x8000 ? v - 0x10000 : v;
}

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static void copy_value(char *to, size_t room, const char *from)
{
    size_t n;
    n = strlen(from);
    if (n >= room) n = room - 1;
    memcpy(to, from, n);
    to[n] = '\0';
}

/* ---- connection parameters ---------------------------------------------------------- */

static int set_param(pgwire_params_t *p, const char *key, const char *value, char *error, size_t room)
{
    if (!strcmp(key, "host") || !strcmp(key, "hostaddr")) copy_value(p->host, sizeof(p->host), value);
    else if (!strcmp(key, "port")) copy_value(p->port, sizeof(p->port), value);
    else if (!strcmp(key, "user")) copy_value(p->user, sizeof(p->user), value);
    else if (!strcmp(key, "password")) copy_value(p->password, sizeof(p->password), value);
    else if (!strcmp(key, "dbname")) copy_value(p->dbname, sizeof(p->dbname), value);
    else if (!strcmp(key, "sslmode")) copy_value(p->sslmode, sizeof(p->sslmode), value);
    else if (!strcmp(key, "sslrootcert")) copy_value(p->sslrootcert, sizeof(p->sslrootcert), value);
    else if (!strcmp(key, "application_name")) copy_value(p->application, sizeof(p->application), value);
    else if (!strcmp(key, "fallback_application_name")) {
        if (!p->application[0]) copy_value(p->application, sizeof(p->application), value);
    } else if (!strcmp(key, "options")) copy_value(p->options, sizeof(p->options), value);
    else if (!strcmp(key, "connect_timeout")) p->connect_timeout = atoi(value);
    else if (strcmp(key, "client_encoding") && strcmp(key, "sslcert") && strcmp(key, "sslkey") &&
             strcmp(key, "sslcompression") && strcmp(key, "sslsni") && strcmp(key, "target_session_attrs") &&
             strcmp(key, "gssencmode") && strcmp(key, "keepalives") && strcmp(key, "keepalives_idle") &&
             strcmp(key, "keepalives_interval") && strcmp(key, "keepalives_count") && strcmp(key, "passfile")) {
        char text[160];
        sprintf(text, "invalid connection option \"%.100s\"", key);
        fail(error, room, text);
        return 0;
    }
    if (!strcmp(key, "sslmode") && strcmp(value, "disable") && strcmp(value, "allow") && strcmp(value, "prefer") &&
        strcmp(value, "require") && strcmp(value, "verify-ca") && strcmp(value, "verify-full")) {
        char text[160];
        sprintf(text, "invalid sslmode value: \"%.100s\"", value);
        fail(error, room, text);
        return 0;
    }
    return 1;
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* s[0..n) percent-decoded into out (room bytes). */
static int decode(const char *s, size_t n, char *out, size_t room)
{
    size_t i, k;
    for (i = k = 0; i < n; i++) {
        int c;
        c = (unsigned char)s[i];
        if (c == '%') {
            int hi, lo;
            if (i + 2 >= n) return 0;
            hi = hex_digit((unsigned char)s[i + 1]);
            lo = hex_digit((unsigned char)s[i + 2]);
            if (hi < 0 || lo < 0) return 0;
            c = hi * 16 + lo;
            i += 2;
        }
        if (k + 1 >= room) return 0;
        out[k++] = (char)c;
    }
    out[k] = '\0';
    return 1;
}

static int parse_url(const char *url, pgwire_params_t *p, char *error, size_t room)
{
    const char *s, *end, *at, *host, *slash, *query, *colon;
    char text[512];
    s = strstr(url, "://") + 3;
    slash = s + strcspn(s, "/?");
    end = slash;
    /* user[:password]@ */
    at = NULL;
    {
        const char *k;
        for (k = s; k < end; k++) if (*k == '@') at = k;
    }
    if (at) {
        colon = s;
        while (colon < at && *colon != ':') colon++;
        if (!decode(s, (size_t)(colon - s), text, sizeof(text))) goto bad;
        if (text[0]) copy_value(p->user, sizeof(p->user), text);
        if (colon < at) {
            if (!decode(colon + 1, (size_t)(at - colon - 1), text, sizeof(text))) goto bad;
            copy_value(p->password, sizeof(p->password), text);
        }
        host = at + 1;
    } else host = s;
    /* host[:port], [v6]:port */
    if (host < end) {
        const char *host_end, *port;
        if (*host == '[') {
            host_end = host;
            while (host_end < end && *host_end != ']') host_end++;
            if (host_end == end) goto bad;
            if (!decode(host + 1, (size_t)(host_end - host - 1), text, sizeof(text))) goto bad;
            port = host_end + 1;
        } else {
            host_end = host;
            while (host_end < end && *host_end != ':') host_end++;
            if (!decode(host, (size_t)(host_end - host), text, sizeof(text))) goto bad;
            port = host_end;
        }
        if (text[0]) copy_value(p->host, sizeof(p->host), text);
        if (port < end && *port == ':') {
            if (!decode(port + 1, (size_t)(end - port - 1), text, sizeof(text))) goto bad;
            if (text[0]) copy_value(p->port, sizeof(p->port), text);
        }
    }
    /* /dbname */
    query = slash + strcspn(slash, "?");
    if (*slash == '/' && query > slash + 1) {
        if (!decode(slash + 1, (size_t)(query - slash - 1), text, sizeof(text))) goto bad;
        copy_value(p->dbname, sizeof(p->dbname), text);
    }
    /* ?key=value&... */
    if (*query == '?') {
        const char *k;
        k = query + 1;
        while (*k) {
            const char *amp, *eq;
            char key[64];
            amp = k + strcspn(k, "&");
            eq = k;
            while (eq < amp && *eq != '=') eq++;
            if (eq == amp) {
                sprintf(text, "missing \"=\" after \"%.*s\" in the URI's parameters", (int)(amp - k > 100 ? 100 : amp - k), k);
                fail(error, room, text);
                return 0;
            }
            if (!decode(k, (size_t)(eq - k), key, sizeof(key)) || !decode(eq + 1, (size_t)(amp - eq - 1), text, sizeof(text)))
                goto bad;
            if (!set_param(p, key, text, error, room)) return 0;
            k = *amp ? amp + 1 : amp;
        }
    }
    return 1;
bad:
    fail(error, room, "invalid URI: a percent escape is wrong or a part is too long");
    return 0;
}

int pgwire_parse(const char *conninfo, pgwire_params_t *p, char *error, size_t room)
{
    const char *s;
    if (!strncmp(conninfo, "postgresql://", 13) || !strncmp(conninfo, "postgres://", 11))
        return parse_url(conninfo, p, error, room);
    s = conninfo;
    for (;;) {
        char key[64], value[512];
        size_t k, v;
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        if (!*s) return 1;
        for (k = 0; *s && *s != '=' && *s != ' ' && *s != '\t'; s++)
            if (k + 1 < sizeof(key)) key[k++] = *s;
        key[k] = '\0';
        while (*s == ' ' || *s == '\t') s++;
        if (*s != '=') {
            char text[160];
            sprintf(text, "missing \"=\" after \"%.100s\" in connection info string", key);
            fail(error, room, text);
            return 0;
        }
        s++;
        while (*s == ' ' || *s == '\t') s++;
        v = 0;
        if (*s == '\'') {
            s++;
            while (*s && *s != '\'') {
                if (*s == '\\' && s[1]) s++;
                if (v + 1 < sizeof(value)) value[v++] = *s;
                s++;
            }
            if (*s != '\'') {
                fail(error, room, "unterminated quoted string in connection info string");
                return 0;
            }
            s++;
        } else {
            while (*s && *s != ' ' && *s != '\t' && *s != '\n') {
                if (*s == '\\' && s[1]) s++;
                if (v + 1 < sizeof(value)) value[v++] = *s;
                s++;
            }
        }
        value[v] = '\0';
        if (!set_param(p, key, value, error, room)) return 0;
    }
}

static void from_env(char *field, size_t room, const char *name)
{
    const char *value;
    if (field[0]) return;
    value = getenv(name);
    if (value && *value) copy_value(field, room, value);
}

void pgwire_defaults(pgwire_params_t *p)
{
    from_env(p->host, sizeof(p->host), "PGHOST");
    from_env(p->port, sizeof(p->port), "PGPORT");
    from_env(p->user, sizeof(p->user), "PGUSER");
    from_env(p->password, sizeof(p->password), "PGPASSWORD");
    from_env(p->dbname, sizeof(p->dbname), "PGDATABASE");
    from_env(p->sslmode, sizeof(p->sslmode), "PGSSLMODE");
    from_env(p->sslrootcert, sizeof(p->sslrootcert), "PGSSLROOTCERT");
    from_env(p->application, sizeof(p->application), "PGAPPNAME");
    from_env(p->options, sizeof(p->options), "PGOPTIONS");
    if (!p->connect_timeout && getenv("PGCONNECT_TIMEOUT")) p->connect_timeout = atoi(getenv("PGCONNECT_TIMEOUT"));
    if (!p->port[0]) strcpy(p->port, "5432");
    if (!p->user[0]) {
        struct passwd *pw;
        const char *name;
        pw = getpwuid(geteuid());
        name = pw && pw->pw_name ? pw->pw_name : getenv("USER");
        copy_value(p->user, sizeof(p->user), name ? name : "dsadb");
    }
    if (!p->dbname[0]) copy_value(p->dbname, sizeof(p->dbname), p->user);
    if (!p->sslmode[0]) strcpy(p->sslmode, "prefer");
    if (!p->application[0]) strcpy(p->application, "dsadb");
    if (!p->host[0]) {
        /* A Unix socket where a server listens, as dsadb --serve and
         * PostgreSQL put them; else TCP to localhost. */
        static const char *const places[] = { "/tmp", "/run/postgresql", "/var/run/postgresql" };
        struct stat st;
        char path[300];
        size_t i;
        for (i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
            sprintf(path, "%s/.s.PGSQL.%.10s", places[i], p->port);
            if (stat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
                strcpy(p->host, places[i]);
                break;
            }
        }
        if (!p->host[0]) strcpy(p->host, "localhost");
    }
}

/* One field of a .pgpass line, \: and \\ unescaped; the next field's start. */
static const char *pgpass_field(const char *s, char *out, size_t room)
{
    size_t k;
    k = 0;
    while (*s && *s != ':' && *s != '\n' && *s != '\r') {
        if (*s == '\\' && s[1]) s++;
        if (k + 1 < room) out[k++] = *s;
        s++;
    }
    out[k] = '\0';
    return *s == ':' ? s + 1 : s;
}

int pgwire_pgpass(pgwire_params_t *p)
{
    char path[512], line[1024], f[5][256];
    const char *file, *home, *host;
    struct stat st;
    FILE *in;
    int found;
    if (p->password[0]) return 0;
    file = getenv("PGPASSFILE");
    if (!file || !*file) {
        home = getenv("HOME");
        if (!home) return 0;
        sprintf(path, "%.480s/.pgpass", home);
        file = path;
    }
    if (stat(file, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (st.st_mode & (S_IRWXG | S_IRWXO)) {
        fprintf(stderr, "WARNING:  password file \"%s\" has group or world access; permissions should be u=rw (0600) or less\n",
                file);
        return 0;
    }
    in = fopen(file, "r");
    if (!in) return 0;
    host = p->host[0] == '/' ? "localhost" : p->host;
    found = 0;
    while (!found && fgets(line, sizeof(line), in)) {
        const char *s;
        int k;
        if (line[0] == '#' || line[0] == '\n') continue;
        s = line;
        for (k = 0; k < 5; k++) s = pgpass_field(s, f[k], sizeof(f[k]));
        if ((!strcmp(f[0], "*") || !strcmp(f[0], host)) && (!strcmp(f[1], "*") || !strcmp(f[1], p->port)) &&
            (!strcmp(f[2], "*") || !strcmp(f[2], p->dbname)) && (!strcmp(f[3], "*") || !strcmp(f[3], p->user))) {
            copy_value(p->password, sizeof(p->password), f[4]);
            found = 1;
        }
    }
    fclose(in);
    return found;
}

/* ---- sending and receiving ---------------------------------------------------------- */

static void put(pgwire_t *c, const void *data, size_t n)
{
    if (c->out_failed) return;
    if (c->out_used + n > c->out_capacity) {
        unsigned char *grown;
        size_t want;
        want = c->out_capacity ? c->out_capacity : 1024;
        while (want < c->out_used + n) want *= 2;
        grown = (unsigned char *)realloc(c->out, want);
        if (!grown) { c->out_failed = 1; return; }
        c->out = grown;
        c->out_capacity = want;
    }
    memcpy(c->out + c->out_used, data, n);
    c->out_used += n;
}

static void put_string(pgwire_t *c, const char *s)
{
    put(c, s, strlen(s) + 1);
}

static void put_int32(pgwire_t *c, unsigned long v)
{
    unsigned char b[4];
    put32(b, v);
    put(c, b, 4);
}

/* A message begins: its type byte (0: none, the startup's) and its length's place. */
static size_t begin(pgwire_t *c, int type)
{
    size_t at;
    if (type) {
        unsigned char t;
        t = (unsigned char)type;
        put(c, &t, 1);
    }
    at = c->out_used;
    put_int32(c, 0);
    return at;
}

static void finish(pgwire_t *c, size_t at)
{
    if (!c->out_failed) put32(c->out + at, (unsigned long)(c->out_used - at));
}

static int flush_out(pgwire_t *c, char *error, size_t room)
{
    size_t done;
    if (c->out_failed) {
        c->out_used = 0;
        c->out_failed = 0;
        fail(error, room, "out of memory");
        return 0;
    }
    done = 0;
    while (done < c->out_used) {
        long n;
#ifdef DSADB_TLS
        if (c->ssl) {
            int k;
            k = SSL_write(c->ssl, c->out + done, (int)(c->out_used - done > 1048576 ? 1048576 : c->out_used - done));
            if (k > 0) { done += (size_t)k; continue; }
            k = SSL_get_error(c->ssl, k);
            if (k == SSL_ERROR_WANT_WRITE || k == SSL_ERROR_WANT_READ) continue;
            c->out_used = 0;
            fail(error, room, "could not send data to the server: the TLS connection failed");
            return 0;
        }
#endif
        n = (long)send(c->fd, c->out + done, c->out_used - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            char text[160];
            c->out_used = 0;
            sprintf(text, "could not send data to the server: %.100s", strerror(errno));
            fail(error, room, text);
            return 0;
        }
        done += (size_t)n;
    }
    c->out_used = 0;
    return 1;
}

static int read_more(pgwire_t *c, char *error, size_t room)
{
    long n;
    if (c->in_start) {
        memmove(c->in, c->in + c->in_start, c->in_used - c->in_start);
        c->in_used -= c->in_start;
        c->in_start = 0;
    }
    if (c->in_used == c->in_capacity) {
        unsigned char *grown;
        size_t want;
        want = c->in_capacity ? c->in_capacity * 2 : 65536;
        grown = (unsigned char *)realloc(c->in, want);
        if (!grown) { fail(error, room, "out of memory"); return 0; }
        c->in = grown;
        c->in_capacity = want;
    }
    for (;;) {
        if (c->interrupt && *c->interrupt && !c->cancel_sent) {
            c->cancel_sent = 1;
            pgwire_cancel(c);
        }
#ifdef DSADB_TLS
        if (c->ssl) {
            int k;
            k = SSL_read(c->ssl, c->in + c->in_used,
                         (int)(c->in_capacity - c->in_used > 1048576 ? 1048576 : c->in_capacity - c->in_used));
            if (k > 0) { c->in_used += (size_t)k; return 1; }
            k = SSL_get_error(c->ssl, k);
            if (k == SSL_ERROR_WANT_READ || k == SSL_ERROR_WANT_WRITE || (k == SSL_ERROR_SYSCALL && errno == EINTR))
                continue;
            fail(error, room, "the server closed the connection unexpectedly");
            return 0;
        }
#endif
        n = (long)recv(c->fd, c->in + c->in_used, c->in_capacity - c->in_used, 0);
        if (n > 0) { c->in_used += (size_t)n; return 1; }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) fail(error, room, "the server closed the connection unexpectedly");
        else {
            char text[160];
            sprintf(text, "could not receive data from the server: %.100s", strerror(errno));
            fail(error, room, text);
        }
        return 0;
    }
}

/* The next message: its type, body and length. */
static int next_message(pgwire_t *c, int *type, const unsigned char **body, size_t *n, char *error, size_t room)
{
    unsigned long length;
    while (c->in_used - c->in_start < 5)
        if (!read_more(c, error, room)) return 0;
    length = get32(c->in + c->in_start + 1);
    if (length < 4 || length > MESSAGE_LIMIT) {
        fail(error, room, "the server sent a malformed message");
        return 0;
    }
    while (c->in_used - c->in_start < 1 + (size_t)length)
        if (!read_more(c, error, room)) return 0;
    *type = c->in[c->in_start];
    *body = c->in + c->in_start + 5;
    *n = (size_t)length - 4;
    c->in_start += 1 + (size_t)length;
    return 1;
}

static void read_fields(const unsigned char *body, size_t n, pgwire_fields_t *f)
{
    size_t i;
    memset(f, 0, sizeof(*f));
    for (i = 0; i < n && body[i];) {
        int code;
        const char *value;
        code = body[i++];
        value = (const char *)body + i;
        while (i < n && body[i]) i++;
        if (i >= n) break;
        i++;
        switch (code) {
        case 'V': f->severity = value; break;
        case 'S': if (!f->severity) f->severity = value; break;
        case 'C': f->sqlstate = value; break;
        case 'M': f->message = value; break;
        case 'D': f->detail = value; break;
        case 'H': f->hint = value; break;
        case 'P': f->position = value; break;
        case 'W': f->context = value; break;
        default: break;
        }
    }
}

static void set_parameter(pgwire_t *c, const char *name, const char *value)
{
    parameter_t *p;
    char *copy;
    for (p = c->parameters; p; p = p->next)
        if (!strcmp(p->name, name)) break;
    copy = (char *)malloc(strlen(value) + 1);
    if (!copy) return;
    strcpy(copy, value);
    if (p) {
        free(p->value);
        p->value = copy;
        return;
    }
    p = (parameter_t *)malloc(sizeof(*p));
    if (!p) { free(copy); return; }
    p->name = (char *)malloc(strlen(name) + 1);
    if (!p->name) { free(copy); free(p); return; }
    strcpy(p->name, name);
    p->value = copy;
    p->next = c->parameters;
    c->parameters = p;
}

/* A message's NUL-terminated string at *i. */
static const char *body_string(const unsigned char *body, size_t n, size_t *i)
{
    const char *s;
    if (*i >= n) return "";
    s = (const char *)body + *i;
    while (*i < n && body[*i]) (*i)++;
    if (*i < n) (*i)++;
    return s;
}

/* ---- connecting ------------------------------------------------------------------------ */

static int connect_within(int fd, const struct sockaddr *a, socklen_t n, int seconds)
{
    int flags, r, err;
    socklen_t len;
    struct pollfd p;
    flags = fcntl(fd, F_GETFL, 0);
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    r = connect(fd, a, n);
    if (r != 0 && errno == EINPROGRESS) {
        p.fd = fd;
        p.events = POLLOUT;
        p.revents = 0;
        do r = poll(&p, 1, seconds > 0 ? seconds * 1000 : -1); while (r < 0 && errno == EINTR);
        if (r == 0) { errno = ETIMEDOUT; r = -1; }
        else if (r > 0) {
            err = 0;
            len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) err = errno;
            if (err) { errno = err; r = -1; }
            else r = 0;
        }
    }
    err = errno;
    (void)fcntl(fd, F_SETFL, flags);
    errno = err;
    return r;
}

static int open_socket(pgwire_t *c, char *error, size_t room)
{
    char text[600];
    const pgwire_params_t *p;
    p = &c->params;
    if (p->host[0] == '/') {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (strlen(p->host) > 80) {
            fail(error, room, "the Unix socket's path is too long");
            return 0;
        }
        sprintf(addr.sun_path, "%.80s/.s.PGSQL.%.10s", p->host, p->port);
        c->fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (c->fd < 0 || connect(c->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            sprintf(text, "connection to server on socket \"%.300s\" failed: %.100s", addr.sun_path, strerror(errno));
            fail(error, room, text);
            if (c->fd >= 0) close(c->fd);
            c->fd = -1;
            return 0;
        }
        memcpy(&c->address, &addr, sizeof(addr));
        c->address_length = sizeof(addr);
        return 1;
    } else {
        struct addrinfo hints, *found, *a;
        int rc, saved;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        rc = getaddrinfo(p->host, p->port, &hints, &found);
        if (rc != 0) {
            sprintf(text, "could not translate host name \"%.200s\" to address: %.100s", p->host, gai_strerror(rc));
            fail(error, room, text);
            return 0;
        }
        c->fd = -1;
        saved = 0;
        for (a = found; a; a = a->ai_next) {
            c->fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (c->fd < 0) { saved = errno; continue; }
            if (connect_within(c->fd, a->ai_addr, a->ai_addrlen, p->connect_timeout) == 0) {
                int one;
                one = 1;
                (void)setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                if (a->ai_addrlen <= sizeof(c->address)) {
                    memcpy(&c->address, a->ai_addr, a->ai_addrlen);
                    c->address_length = a->ai_addrlen;
                }
                break;
            }
            saved = errno;
            close(c->fd);
            c->fd = -1;
        }
        freeaddrinfo(found);
        if (c->fd < 0) {
            sprintf(text, "connection to server at \"%.200s\", port %.10s failed: %.100s", p->host, p->port,
                    strerror(saved ? saved : ECONNREFUSED));
            fail(error, room, text);
            return 0;
        }
        return 1;
    }
}

#ifdef DSADB_TLS
static int tls_start(pgwire_t *c, char *error, size_t room)
{
    char text[400], path[512];
    const char *mode;
    int verify;
    mode = c->params.sslmode;
    verify = !strcmp(mode, "verify-ca") || !strcmp(mode, "verify-full");
    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx) { fail(error, room, "could not create a TLS context"); return 0; }
    (void)SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION);
    if (verify) {
        const char *root;
        root = c->params.sslrootcert;
        if (!root[0]) {
            const char *home;
            home = getenv("HOME");
            sprintf(path, "%.480s/.postgresql/root.crt", home ? home : "");
            root = path;
        }
        if (SSL_CTX_load_verify_locations(c->ctx, root, NULL) != 1) {
            sprintf(text, "could not read root certificate file \"%.300s\"", root);
            fail(error, room, text);
            return 0;
        }
        SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, NULL);
    }
    c->ssl = SSL_new(c->ctx);
    if (!c->ssl || SSL_set_fd(c->ssl, c->fd) != 1) { fail(error, room, "could not start TLS"); return 0; }
    if (strspn(c->params.host, "0123456789.:abcdefABCDEF") != strlen(c->params.host) || strchr(c->params.host, '-'))
        (void)SSL_set_tlsext_host_name(c->ssl, c->params.host);
    if (!strcmp(mode, "verify-full") && SSL_set1_host(c->ssl, c->params.host) != 1) {
        fail(error, room, "could not set the host name to verify");
        return 0;
    }
    if (SSL_connect(c->ssl) != 1) {
        unsigned long e;
        char reason[256];
        e = ERR_get_error();
        ERR_error_string_n(e, reason, sizeof(reason));
        sprintf(text, "TLS handshake failed: %.300s", e ? reason : "the server closed the connection");
        fail(error, room, text);
        return 0;
    }
    if (verify && SSL_get_verify_result(c->ssl) != X509_V_OK) {
        sprintf(text, "the server's certificate could not be verified: %.200s",
                X509_verify_cert_error_string(SSL_get_verify_result(c->ssl)));
        fail(error, room, text);
        return 0;
    }
    sprintf(c->tls_name, "%.40s, cipher %.100s", SSL_get_version(c->ssl), SSL_get_cipher(c->ssl));
    return 1;
}
#endif

/* TCP: TLS as sslmode asks, when the server takes it. */
static int negotiate_tls(pgwire_t *c, char *error, size_t room)
{
    const char *mode;
    int required;
    mode = c->params.sslmode;
    required = !strcmp(mode, "require") || !strcmp(mode, "verify-ca") || !strcmp(mode, "verify-full");
    if (c->params.host[0] == '/' || !strcmp(mode, "disable") || !strcmp(mode, "allow")) return 1;
#ifdef DSADB_TLS
    {
        unsigned char request[8], answer;
        long n;
        put32(request, 8);
        put32(request + 4, SSL_REQUEST);
        if (send(c->fd, request, 8, MSG_NOSIGNAL) != 8) {
            fail(error, room, "could not send the TLS request");
            return 0;
        }
        do n = (long)recv(c->fd, &answer, 1, 0); while (n < 0 && errno == EINTR);
        if (n != 1) {
            fail(error, room, "the server closed the connection during the TLS request");
            return 0;
        }
        if (answer == 'S') return tls_start(c, error, room);
        if (answer != 'N') {
            fail(error, room, "the server answered the TLS request with something else");
            return 0;
        }
        if (required) {
            fail(error, room, "the server does not support TLS, but sslmode requires it");
            return 0;
        }
        return 1;
    }
#else
    if (required) {
        fail(error, room, "sslmode requires TLS, which this build of dsadb lacks (make TLS=1)");
        return 0;
    }
    return 1;
#endif
}

static int authenticate(pgwire_t *c, const unsigned char *body, size_t n, db_scram_client_t *scram, char *error,
                        size_t room)
{
    unsigned long code;
    char out[512], text[160];
    size_t k, at;
    if (n < 4) {
        fail(error, room, "the server sent a malformed authentication request");
        return PGWIRE_FAILED;
    }
    code = get32(body);
    if (code == 0) return PGWIRE_OK;
    if ((code == 3 || code == 5 || code == 10) && !c->params.password[0]) return PGWIRE_PASSWORD;
    switch (code) {
    case 3:
        at = begin(c, 'p');
        put_string(c, c->params.password);
        finish(c, at);
        break;
    case 5: {
        /* "md5" and md5(md5(password user) salt), in hexadecimal. */
        unsigned char digest[16];
        char inner[33], *joined;
        size_t pn, un, i;
        static const char hex[] = "0123456789abcdef";
        if (n < 8) {
            fail(error, room, "the server sent a malformed md5 request");
            return PGWIRE_FAILED;
        }
        pn = strlen(c->params.password);
        un = strlen(c->params.user);
        joined = (char *)malloc(pn + un + 33);
        if (!joined) {
            fail(error, room, "out of memory");
            return PGWIRE_FAILED;
        }
        memcpy(joined, c->params.password, pn);
        memcpy(joined + pn, c->params.user, un);
        db_md5_digest((const unsigned char *)joined, pn + un, digest);
        for (i = 0; i < 16; i++) {
            inner[2 * i] = hex[digest[i] >> 4];
            inner[2 * i + 1] = hex[digest[i] & 15];
        }
        memcpy(joined, inner, 32);
        memcpy(joined + 32, body + 4, 4);
        db_md5_digest((const unsigned char *)joined, 36, digest);
        free(joined);
        strcpy(out, "md5");
        for (i = 0; i < 16; i++) {
            out[3 + 2 * i] = hex[digest[i] >> 4];
            out[4 + 2 * i] = hex[digest[i] & 15];
        }
        out[35] = '\0';
        at = begin(c, 'p');
        put_string(c, out);
        finish(c, at);
        break;
    }
    case 10: {
        size_t i;
        int offered;
        offered = 0;
        for (i = 4; i < n && body[i];) {
            const char *mechanism;
            mechanism = body_string(body, n, &i);
            if (!strcmp(mechanism, "SCRAM-SHA-256")) offered = 1;
        }
        if (!offered) {
            fail(error, room, "the server offers no SASL mechanism this client knows (SCRAM-SHA-256)");
            return PGWIRE_FAILED;
        }
        k = db_scram_client_first(scram, out, sizeof(out));
        if (!k) {
            fail(error, room, "could not begin SCRAM");
            return PGWIRE_FAILED;
        }
        at = begin(c, 'p');
        put_string(c, "SCRAM-SHA-256");
        put_int32(c, (unsigned long)k);
        put(c, out, k);
        finish(c, at);
        break;
    }
    case 11:
        k = db_scram_client_final(scram, c->params.password, (const char *)body + 4, n - 4, out, sizeof(out));
        if (!k) {
            fail(error, room, "the server's SCRAM message is malformed");
            return PGWIRE_FAILED;
        }
        at = begin(c, 'p');
        put(c, out, k);
        finish(c, at);
        break;
    case 12:
        if (!db_scram_client_verify(scram, (const char *)body + 4, n - 4)) {
            fail(error, room, "the server's SCRAM signature is wrong: it does not know the password");
            return PGWIRE_FAILED;
        }
        return PGWIRE_OK;
    default:
        sprintf(text, "the server asks for an authentication method this client lacks (%lu)", code);
        fail(error, room, text);
        return PGWIRE_FAILED;
    }
    return flush_out(c, error, room) ? PGWIRE_OK : PGWIRE_FAILED;
}

int pgwire_connect(const pgwire_params_t *p, volatile sig_atomic_t *interrupt, pgwire_t **out, char *error,
                   size_t room)
{
    pgwire_t *c;
    db_scram_client_t scram;
    size_t at;
    int type, result;
    const unsigned char *body;
    size_t n;
    *out = NULL;
    c = (pgwire_t *)calloc(1, sizeof(*c));
    if (!c) { fail(error, room, "out of memory"); return PGWIRE_FAILED; }
    c->fd = -1;
    c->params = *p;
    c->interrupt = interrupt;
    c->status = 'I';
    memset(&scram, 0, sizeof(scram));
    if (!open_socket(c, error, room) || !negotiate_tls(c, error, room)) {
        pgwire_close(c);
        return PGWIRE_FAILED;
    }
    at = begin(c, 0);
    put_int32(c, PROTOCOL_3_0);
    put_string(c, "user");
    put_string(c, p->user);
    put_string(c, "database");
    put_string(c, p->dbname);
    put_string(c, "application_name");
    put_string(c, p->application);
    put_string(c, "client_encoding");
    put_string(c, "UTF8");
    if (p->options[0]) {
        put_string(c, "options");
        put_string(c, p->options);
    }
    put(c, "", 1);
    finish(c, at);
    if (!flush_out(c, error, room)) {
        pgwire_close(c);
        return PGWIRE_FAILED;
    }
    for (;;) {
        if (!next_message(c, &type, &body, &n, error, room)) {
            pgwire_close(c);
            return PGWIRE_FAILED;
        }
        switch (type) {
        case 'R':
            result = authenticate(c, body, n, &scram, error, room);
            if (result != PGWIRE_OK) {
                pgwire_close(c);
                return result;
            }
            break;
        case 'E': {
            pgwire_fields_t f;
            char text[400];
            read_fields(body, n, &f);
            sprintf(text, "%.20s:  %.360s", f.severity ? f.severity : "FATAL", f.message ? f.message : "connection refused");
            fail(error, room, text);
            pgwire_close(c);
            return PGWIRE_FAILED;
        }
        case 'S': {
            size_t i;
            const char *name, *value;
            i = 0;
            name = body_string(body, n, &i);
            value = body_string(body, n, &i);
            set_parameter(c, name, value);
            break;
        }
        case 'K':
            if (n >= 8) {
                c->pid = (long)get32(body);
                c->key_length = n - 4 > sizeof(c->key) ? sizeof(c->key) : n - 4;
                memcpy(c->key, body + 4, c->key_length);
            }
            break;
        case 'Z':
            if (n >= 1) c->status = body[0];
            *out = c;
            return PGWIRE_OK;
        default:
            /* NoticeResponse, NegotiateProtocolVersion: nothing to do. */
            break;
        }
    }
}

/* ---- queries ------------------------------------------------------------------------- */

static int row_values(pgwire_t *c, const unsigned char *body, size_t n, int *count)
{
    size_t i, total, at;
    int k, columns;
    if (n < 2) return 0;
    columns = get16(body);
    if (columns < 0) return 0;
    if ((size_t)columns > c->value_capacity) {
        const char **values;
        size_t *lengths;
        values = (const char **)realloc((void *)c->values, (size_t)columns * sizeof(char *));
        if (!values) return 0;
        c->values = values;
        lengths = (size_t *)realloc(c->lengths, (size_t)columns * sizeof(size_t));
        if (!lengths) return 0;
        c->lengths = lengths;
        c->value_capacity = (size_t)columns;
    }
    total = n + (size_t)columns;
    if (total > c->scratch_capacity) {
        char *grown;
        grown = (char *)realloc(c->scratch, total);
        if (!grown) return 0;
        c->scratch = grown;
        c->scratch_capacity = total;
    }
    i = 2;
    at = 0;
    for (k = 0; k < columns; k++) {
        unsigned long length;
        if (i + 4 > n) return 0;
        length = get32(body + i);
        i += 4;
        if (length == 0xFFFFFFFFUL) {
            c->values[k] = NULL;
            c->lengths[k] = 0;
            continue;
        }
        if (i + length > n) return 0;
        memcpy(c->scratch + at, body + i, length);
        c->scratch[at + length] = '\0';
        c->values[k] = c->scratch + at;
        c->lengths[k] = length;
        at += length + 1;
        i += length;
    }
    *count = columns;
    return 1;
}

static int row_description(const pgwire_events_t *events, const unsigned char *body, size_t n)
{
    const char **names;
    unsigned long *types;
    size_t i;
    int count, k;
    if (n < 2) return 0;
    count = get16(body);
    if (count < 0) return 0;
    names = (const char **)malloc((size_t)(count ? count : 1) * sizeof(char *));
    types = (unsigned long *)malloc((size_t)(count ? count : 1) * sizeof(unsigned long));
    if (!names || !types) { free((void *)names); free(types); return 0; }
    i = 2;
    for (k = 0; k < count; k++) {
        names[k] = body_string(body, n, &i);
        if (i + 18 > n) { free((void *)names); free(types); return 0; }
        types[k] = get32(body + i + 6);
        i += 18;
    }
    if (events->columns) events->columns(events->user, count, names, types);
    free((void *)names);
    free(types);
    return 1;
}

int pgwire_query(pgwire_t *c, const char *sql, const pgwire_events_t *events, char *error, size_t room)
{
    size_t at, n;
    int type;
    const unsigned char *body;
    c->cancel_sent = 0;
    at = begin(c, 'Q');
    put_string(c, sql);
    finish(c, at);
    if (!flush_out(c, error, room)) return 0;
    for (;;) {
        if (!next_message(c, &type, &body, &n, error, room)) return 0;
        switch (type) {
        case 'T':
            if (!row_description(events, body, n)) { fail(error, room, "the server sent a malformed RowDescription"); return 0; }
            break;
        case 'D': {
            int count;
            if (!row_values(c, body, n, &count)) { fail(error, room, "the server sent a malformed DataRow"); return 0; }
            if (events->row) events->row(events->user, count, c->values, c->lengths);
            break;
        }
        case 'C':
            if (events->complete) events->complete(events->user, (const char *)body);
            break;
        case 'E': case 'N': {
            pgwire_fields_t f;
            read_fields(body, n, &f);
            if (type == 'E' && events->error) events->error(events->user, &f);
            if (type == 'N' && events->notice) events->notice(events->user, &f);
            break;
        }
        case 'A': {
            size_t i;
            long pid;
            const char *channel, *payload;
            if (n < 4) break;
            pid = (long)get32(body);
            i = 4;
            channel = body_string(body, n, &i);
            payload = body_string(body, n, &i);
            if (events->notify) events->notify(events->user, pid, channel, payload);
            break;
        }
        case 'S': {
            size_t i;
            const char *name, *value;
            i = 0;
            name = body_string(body, n, &i);
            value = body_string(body, n, &i);
            set_parameter(c, name, value);
            break;
        }
        case 'G': {
            /* COPY FROM STDIN: the data, then CopyDone or CopyFail. */
            char block[65536];
            long got;
            for (;;) {
                got = events->copy_in ? events->copy_in(events->user, block, sizeof(block)) : -1;
                if (got <= 0) break;
                at = begin(c, 'd');
                put(c, block, (size_t)got);
                finish(c, at);
                if (!flush_out(c, error, room)) return 0;
            }
            if (got == 0) {
                at = begin(c, 'c');
                finish(c, at);
            } else {
                at = begin(c, 'f');
                put_string(c, events->copy_in ? "COPY was cancelled" : "no data to copy here");
                finish(c, at);
            }
            if (!flush_out(c, error, room)) return 0;
            break;
        }
        case 'H':
            break;
        case 'd':
            if (events->copy_out) events->copy_out(events->user, (const char *)body, n);
            break;
        case 'c':
            break;
        case 'W':
            fail(error, room, "the server began a COPY BOTH, which this client does not speak");
            return 0;
        case 'Z':
            if (n >= 1) c->status = body[0];
            return 1;
        default:
            break;
        }
    }
}

int pgwire_status(const pgwire_t *c)
{
    return c->status;
}

const char *pgwire_parameter(const pgwire_t *c, const char *name)
{
    const parameter_t *p;
    for (p = c->parameters; p; p = p->next)
        if (!strcmp(p->name, name)) return p->value;
    return NULL;
}

const pgwire_params_t *pgwire_params(const pgwire_t *c)
{
    return &c->params;
}

const char *pgwire_tls(const pgwire_t *c)
{
#ifdef DSADB_TLS
    return c->ssl ? c->tls_name : NULL;
#else
    (void)c;
    return NULL;
#endif
}

long pgwire_backend_pid(const pgwire_t *c)
{
    return c->pid;
}

void pgwire_cancel(pgwire_t *c)
{
    unsigned char m[12 + 256];
    char ignored;
    int fd;
    long n;
    if (!c->address_length || !c->key_length) return;
    fd = socket(((struct sockaddr *)&c->address)->sa_family, SOCK_STREAM, 0);
    if (fd < 0) return;
    if (connect(fd, (struct sockaddr *)&c->address, c->address_length) == 0) {
        put32(m, (unsigned long)(12 + c->key_length));
        put32(m + 4, CANCEL_REQUEST);
        put32(m + 8, (unsigned long)c->pid);
        memcpy(m + 12, c->key, c->key_length);
        if (send(fd, m, 12 + c->key_length, MSG_NOSIGNAL) == (long)(12 + c->key_length)) {
            /* The server closes the connection once it has acted. */
            do n = (long)recv(fd, &ignored, 1, 0); while (n > 0);
        }
    }
    close(fd);
}

void pgwire_close(pgwire_t *c)
{
    parameter_t *p, *next;
    if (!c) return;
    if (c->fd >= 0 && c->status) {
        size_t at;
        c->out_used = 0;
        at = begin(c, 'X');
        finish(c, at);
        (void)flush_out(c, NULL, 0);
    }
#ifdef DSADB_TLS
    if (c->ssl) SSL_free(c->ssl);
    if (c->ctx) SSL_CTX_free(c->ctx);
#endif
    if (c->fd >= 0) close(c->fd);
    for (p = c->parameters; p; p = next) {
        next = p->next;
        free(p->name);
        free(p->value);
        free(p);
    }
    free(c->in);
    free(c->out);
    free(c->scratch);
    free((void *)c->values);
    free(c->lengths);
    free(c);
}
