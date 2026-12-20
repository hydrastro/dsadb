/* Automatic failover: the state each member keeps, and the questions
 * members ask one another.
 *
 * The members of a cluster (dsadb --member NAME=CONNINFO, one of them this
 * server's --name) elect a primary as Raft does, over the replication
 * connections they already have:
 *
 *   - Terms number the primaries: each member keeps the latest term it
 *     knows of, whom it voted for in it, and the term of the leader whose
 *     history its store holds (DIR/dsadb.term, synced before it answers).
 *   - The primary asks every member for a reply often, and a lease holds
 *     while it has heard from a majority (itself among them) within half
 *     of --failover-timeout. Without one it is fenced: it refuses writes
 *     (25006), so a primary cut off from the others takes none. Its
 *     commits wait for a quorum of members too (synchronous_standby_names
 *     ANY n of the others), so a commit it reports is held by a majority.
 *   - A replica that hears nothing from its primary for the timeout (and
 *     up to half again, at random, so that two rarely stand at once) asks
 *     the members first whether one of them leads a term as recent as its
 *     own: if so it follows it. Otherwise it asks whether a majority would
 *     vote for it (a pre-vote, which changes nothing: a member cut off
 *     from the others does not raise its term over and over, and can
 *     follow the leader again once it hears it), and then it stands: a
 *     term one past the latest it knows, its own vote, and a vote asked of
 *     each member.
 *   - A member grants a vote once per term, to a candidate whose history
 *     is as recent as its own (the term that made it, then its serial),
 *     and none while it still hears from its primary, or is one.
 *   - With a majority the candidate promotes itself, tells the members,
 *     and they follow it. Any majority holds every reported commit and
 *     votes only for a history that holds them, so none is lost.
 *   - A primary that learns of a later leader stops (DB_SERVE_SUPERSEDED);
 *     started again with the same command line, it asks the members which
 *     one leads, cuts its store back to where that history left its own
 *     (as --rewind-from does) and follows it. */
#include "failover.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STATE_FILE "dsadb.term"

static void copy_name(char *to, size_t room, const char *from)
{
    size_t n;
    n = strlen(from);
    if (n >= room) n = room - 1;
    memcpy(to, from, n);
    to[n] = '\0';
}

int failover_load(const char *directory, failover_state_t *st, char *error, size_t room)
{
    char path[1100], line[256], word[32], value[128];
    FILE *f;
    memset(st, 0, sizeof(*st));
    if (strlen(directory) > 1000) {
        sprintf(error, "%.*s", (int)(room - 1), "the directory's name is too long");
        return -1;
    }
    sprintf(path, "%s/%s", directory, STATE_FILE);
    f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT) return 0;
        sprintf(error, "cannot read %.*s", (int)(room > 40 ? room - 40 : 1), path);
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        value[0] = '\0';
        if (sscanf(line, "%31s %127s", word, value) < 1) continue;
        if (!strcmp(word, "term")) st->term = strtoul(value, NULL, 10);
        else if (!strcmp(word, "history")) st->history_term = strtoul(value, NULL, 10);
        else if (!strcmp(word, "voted")) copy_name(st->voted, sizeof(st->voted), strcmp(value, "-") ? value : "");
        else if (!strcmp(word, "leader")) copy_name(st->leader, sizeof(st->leader), strcmp(value, "-") ? value : "");
    }
    fclose(f);
    return 1;
}

int failover_save(const char *directory, const failover_state_t *st, char *error, size_t room)
{
    char path[1100], temporary[1100], text[512];
    int fd, n;
    if (strlen(directory) > 1000) {
        sprintf(error, "%.*s", (int)(room - 1), "the directory's name is too long");
        return 0;
    }
    sprintf(path, "%s/%s", directory, STATE_FILE);
    sprintf(temporary, "%s/%s.new", directory, STATE_FILE);
    n = sprintf(text, "term %lu\nhistory %lu\nvoted %.63s\nleader %.63s\n", st->term, st->history_term,
                st->voted[0] ? st->voted : "-", st->leader[0] ? st->leader : "-");
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, text, (size_t)n) != n || fsync(fd) != 0) {
        sprintf(error, "cannot write %.*s", (int)(room > 40 ? room - 40 : 1), temporary);
        if (fd >= 0) (void)close(fd);
        return 0;
    }
    (void)close(fd);
    if (rename(temporary, path) != 0) {
        sprintf(error, "cannot rename %.*s", (int)(room > 40 ? room - 40 : 1), temporary);
        return 0;
    }
    fd = open(directory, O_RDONLY);
    if (fd >= 0) {
        (void)fsync(fd);
        (void)close(fd);
    }
    return 1;
}

int failover_member(const db_server_options_t *o, const char *name)
{
    int i;
    for (i = 0; name && i < o->member_count; i++)
        if (!strcmp(o->member_names[i], name)) return i;
    return -1;
}

int failover_majority(const db_server_options_t *o)
{
    return o->member_count / 2 + 1;
}

void failover_conninfo_text(const db_server_options_t *o, int i, char *out)
{
    sprintf(out, "%.900s application_name=%.63s", o->member_conninfos[i], o->name ? o->name : "");
}

int failover_conninfo(const db_server_options_t *o, int i, upstream_conninfo_t *out, char *error, size_t room)
{
    char text[1024];
    failover_conninfo_text(o, i, text);
    return upstream_parse(text, out, error, room);
}

void failover_ask_state(const db_server_options_t *o, int i, long timeout_ms, failover_member_t *out)
{
    upstream_conninfo_t ci;
    char cells[6][128], error[256];
    memset(out, 0, sizeof(*out));
    if (!failover_conninfo(o, i, &ci, error, sizeof(error))) return;
    if (!upstream_command(&ci, "FAILOVER_STATE", cells, 6, timeout_ms, error, sizeof(error))) return;
    out->reached = 1;
    out->term = strtoul(cells[0], NULL, 10);
    copy_name(out->role, sizeof(out->role), cells[1]);
    copy_name(out->leader, sizeof(out->leader), cells[2]);
    out->history_term = strtoul(cells[3], NULL, 10);
    out->serial = strtoul(cells[4], NULL, 10);
    copy_name(out->identity, sizeof(out->identity), cells[5]);
}

int failover_ask_vote(const db_server_options_t *o, int i, unsigned long term, unsigned long history_term,
                      unsigned long serial, int pre, long timeout_ms, unsigned long *their_term)
{
    upstream_conninfo_t ci;
    char cells[2][128], error[256], command[256];
    *their_term = 0;
    if (!failover_conninfo(o, i, &ci, error, sizeof(error))) return -1;
    sprintf(command, "FAILOVER_VOTE %lu %.63s %lu %lu%s", term, o->name, history_term, serial, pre ? " PRE" : "");
    if (!upstream_command(&ci, command, cells, 2, timeout_ms, error, sizeof(error))) return -1;
    *their_term = strtoul(cells[0], NULL, 10);
    return cells[1][0] == 't';
}

int failover_tell_leader(const db_server_options_t *o, int i, unsigned long term, long timeout_ms)
{
    upstream_conninfo_t ci;
    char cells[1][128], error[256], command[256];
    if (!failover_conninfo(o, i, &ci, error, sizeof(error))) return 0;
    sprintf(command, "FAILOVER_LEADER %lu %.63s", term, o->name);
    return upstream_command(&ci, command, cells, 1, timeout_ms, error, sizeof(error));
}
