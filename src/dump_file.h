#ifndef DSADB_DUMP_FILE_H
#define DSADB_DUMP_FILE_H

#include "db.h"

/* Publish a SQL dump at a new path, or report a failure on stderr. */
int cli_dump_file(db_t *db, const char *path);

#endif
