/* The commit the library was built from: build/commit.h, which the
 * Makefile rewrites only when the commit changes, so that this file alone
 * is compiled again. */
#include "db.h"
#include "commit.h"

const char *db_version(void)
{
    return DSADB_COMMIT;
}
