#ifndef DSA_DB_SQLCLI_H
#define DSA_DB_SQLCLI_H

/*
 * SQL/CLI (ISO/IEC 9075-3) over DSA DB: environment, connection and
 * statement handles, parameters and columns bound to C buffers, fetches,
 * diagnostics, transactions and the catalog functions, named as Part 3
 * names them. It is a separate library (libdsadb-cli.a), so that these
 * names do not meet an ODBC driver manager's unless a program asks.
 *
 * Connecting: SQLConnect's server name chooses the database.
 *   NULL, "" or ":memory:"   a new in-memory database
 *   "live:DIRECTORY"         a live directory (created when missing)
 *   "reader:DIRECTORY"       a read-only view of a live directory
 *   "snapshot:FILE"          a snapshot loaded into memory
 *   "paged:FILE"             a read-only paged view of a snapshot
 *   any other name           a live directory of that name
 * User name and authentication are accepted and ignored.
 *
 * One statement per handle; parameters are '?' markers. Conversions
 * follow the standard's rules for the C types listed below; character
 * results are NUL-terminated and truncation is reported as 01004.
 * Calls on one environment and its handles require external
 * serialization, as calls on one database do.
 */

#include <limits.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned char SQLCHAR;
typedef signed short SQLSMALLINT;
typedef unsigned short SQLUSMALLINT;
#if INT_MAX >= 2147483647
typedef int SQLINTEGER;
typedef unsigned int SQLUINTEGER;
#else
typedef long SQLINTEGER;
typedef unsigned long SQLUINTEGER;
#endif
typedef float SQLREAL;
typedef double SQLDOUBLE;
typedef double SQLFLOAT;
typedef void *SQLPOINTER;
typedef SQLSMALLINT SQLRETURN;
typedef void *SQLHANDLE;
typedef SQLHANDLE SQLHENV;
typedef SQLHANDLE SQLHDBC;
typedef SQLHANDLE SQLHSTMT;
typedef SQLHANDLE SQLHDESC;

/* Return codes */
#define SQL_SUCCESS 0
#define SQL_SUCCESS_WITH_INFO 1
#define SQL_NO_DATA 100
#define SQL_ERROR (-1)
#define SQL_INVALID_HANDLE (-2)
#define SQL_NEED_DATA 99
#define SQL_SUCCEEDED(rc) (((rc) & (~1)) == 0)

/* Handle types */
#define SQL_HANDLE_ENV 1
#define SQL_HANDLE_DBC 2
#define SQL_HANDLE_STMT 3
#define SQL_HANDLE_DESC 4
#define SQL_NULL_HANDLE ((SQLHANDLE)0)

/* Lengths and indicators */
#define SQL_NTS (-3)
#define SQL_NULL_DATA (-1)
#define SQL_NO_TOTAL (-4)
#define SQL_MAX_MESSAGE_LENGTH 512

/* SQL data type codes */
#define SQL_UNKNOWN_TYPE 0
#define SQL_CHAR 1
#define SQL_NUMERIC 2
#define SQL_DECIMAL 3
#define SQL_INTEGER 4
#define SQL_SMALLINT 5
#define SQL_FLOAT 6
#define SQL_REAL 7
#define SQL_DOUBLE 8
#define SQL_DATETIME 9
#define SQL_INTERVAL 10
#define SQL_VARCHAR 12
#define SQL_BOOLEAN 16
#define SQL_BLOB 30
#define SQL_CLOB 40
#define SQL_ARRAY 50
#define SQL_MULTISET 55
#define SQL_TYPE_DATE 91
#define SQL_TYPE_TIME 92
#define SQL_TYPE_TIMESTAMP 93
#define SQL_TYPE_TIME_WITH_TIMEZONE 94
#define SQL_TYPE_TIMESTAMP_WITH_TIMEZONE 95
#define SQL_INTERVAL_YEAR_TO_MONTH 107
#define SQL_INTERVAL_DAY_TO_SECOND 110
#define SQL_BIGINT 25
#define SQL_BINARY 60
#define SQL_VARBINARY 61

/* C data type codes for bound buffers */
#define SQL_C_DEFAULT 99
#define SQL_C_CHAR SQL_CHAR
#define SQL_C_INTEGER SQL_INTEGER           /* SQLINTEGER */
#define SQL_C_LONG SQL_INTEGER
#define SQL_C_SMALLINT SQL_SMALLINT         /* SQLSMALLINT */
#define SQL_C_SHORT SQL_SMALLINT
#define SQL_C_REAL SQL_REAL                 /* SQLREAL */
#define SQL_C_FLOAT SQL_REAL
#define SQL_C_DOUBLE SQL_DOUBLE             /* SQLDOUBLE */
#define SQL_C_BINARY SQL_BINARY             /* octets */
#define SQL_C_BIT SQL_BOOLEAN               /* unsigned char, 0 or 1 */

/* Nullability */
#define SQL_NO_NULLS 0
#define SQL_NULLABLE 1
#define SQL_NULLABLE_UNKNOWN 2

/* Parameter direction */
#define SQL_PARAM_INPUT 1

/* SQLFreeStmt options */
#define SQL_CLOSE 0
#define SQL_DROP 1
#define SQL_UNBIND 2
#define SQL_RESET_PARAMS 3

/* SQLEndTran completion types */
#define SQL_COMMIT 0
#define SQL_ROLLBACK 1

/* SQLFetchScroll orientations: NEXT only (a forward-only cursor) */
#define SQL_FETCH_NEXT 1
#define SQL_FETCH_FIRST 2
#define SQL_FETCH_LAST 3
#define SQL_FETCH_PRIOR 4
#define SQL_FETCH_ABSOLUTE 5
#define SQL_FETCH_RELATIVE 6

/* Attributes */
#define SQL_ATTR_OUTPUT_NTS 10001     /* environment: SQL_TRUE only */
#define SQL_ATTR_AUTOCOMMIT 102       /* connection: SQL_AUTOCOMMIT_ON (the default) or _OFF */
#define SQL_AUTOCOMMIT_OFF 0
#define SQL_AUTOCOMMIT_ON 1
#define SQL_ATTR_CURSOR_TYPE 6        /* statement: SQL_CURSOR_FORWARD_ONLY only */
#define SQL_CURSOR_FORWARD_ONLY 0
#define SQL_TRUE 1
#define SQL_FALSE 0

/* SQLColAttribute and descriptor fields */
#define SQL_DESC_TYPE 1002
#define SQL_DESC_LENGTH 1003
#define SQL_DESC_PRECISION 1005
#define SQL_DESC_SCALE 1006
#define SQL_DESC_NULLABLE 1008
#define SQL_DESC_NAME 1011
#define SQL_DESC_COUNT 1001

/* SQLGetDiagField fields */
#define SQL_DIAG_RETURNCODE 1
#define SQL_DIAG_NUMBER 2
#define SQL_DIAG_ROW_COUNT 3
#define SQL_DIAG_SQLSTATE 4
#define SQL_DIAG_NATIVE 5
#define SQL_DIAG_MESSAGE_TEXT 6

/* SQLGetInfo types */
#define SQL_DATA_SOURCE_NAME 2
#define SQL_SERVER_NAME 13
#define SQL_DBMS_NAME 17
#define SQL_DBMS_VER 18
#define SQL_IDENTIFIER_QUOTE_CHAR 29
#define SQL_MAX_COLUMN_NAME_LEN 30
#define SQL_TXN_CAPABLE 46
#define SQL_DEFAULT_TXN_ISOLATION 26
#define SQL_TC_ALL 2
#define SQL_TXN_READ_UNCOMMITTED 1
#define SQL_TXN_READ_COMMITTED 2
#define SQL_TXN_REPEATABLE_READ 4
#define SQL_TXN_SERIALIZABLE 8

/* SQLGetFunctions */
#define SQL_API_ALL_FUNCTIONS 0
#define SQL_API_SQLALLOCHANDLE 1001
#define SQL_API_SQLBINDCOL 4
#define SQL_API_SQLBINDPARAMETER 72
#define SQL_API_SQLCANCEL 5
#define SQL_API_SQLCLOSECURSOR 1003
#define SQL_API_SQLCOLATTRIBUTE 6
#define SQL_API_SQLCOLUMNS 40
#define SQL_API_SQLCONNECT 7
#define SQL_API_SQLDESCRIBECOL 8
#define SQL_API_SQLDISCONNECT 9
#define SQL_API_SQLENDTRAN 1005
#define SQL_API_SQLEXECDIRECT 11
#define SQL_API_SQLEXECUTE 12
#define SQL_API_SQLFETCH 13
#define SQL_API_SQLFETCHSCROLL 1021
#define SQL_API_SQLFREEHANDLE 1006
#define SQL_API_SQLFREESTMT 16
#define SQL_API_SQLGETCONNECTATTR 1007
#define SQL_API_SQLGETDATA 43
#define SQL_API_SQLGETDIAGFIELD 1010
#define SQL_API_SQLGETDIAGREC 1011
#define SQL_API_SQLGETFUNCTIONS 44
#define SQL_API_SQLGETINFO 45
#define SQL_API_SQLGETSTMTATTR 1014
#define SQL_API_SQLMORERESULTS 61
#define SQL_API_SQLNUMPARAMS 63
#define SQL_API_SQLNUMRESULTCOLS 18
#define SQL_API_SQLPREPARE 19
#define SQL_API_SQLPRIMARYKEYS 65
#define SQL_API_SQLROWCOUNT 20
#define SQL_API_SQLSETCONNECTATTR 1016
#define SQL_API_SQLSETENVATTR 1019
#define SQL_API_SQLSETSTMTATTR 1020
#define SQL_API_SQLTABLES 54
#define SQL_API_SQLGETENVATTR 1012

SQLRETURN SQLAllocHandle(SQLSMALLINT type, SQLHANDLE input, SQLHANDLE *output);
SQLRETURN SQLAllocEnv(SQLHENV *env);
SQLRETURN SQLAllocConnect(SQLHENV env, SQLHDBC *dbc);
SQLRETURN SQLAllocStmt(SQLHDBC dbc, SQLHSTMT *stmt);
SQLRETURN SQLFreeHandle(SQLSMALLINT type, SQLHANDLE handle);
SQLRETURN SQLFreeEnv(SQLHENV env);
SQLRETURN SQLFreeConnect(SQLHDBC dbc);
SQLRETURN SQLFreeStmt(SQLHSTMT stmt, SQLUSMALLINT option);
SQLRETURN SQLSetEnvAttr(SQLHENV env, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length);
SQLRETURN SQLGetEnvAttr(SQLHENV env, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER buffer_length,
                        SQLINTEGER *length);

SQLRETURN SQLConnect(SQLHDBC dbc, SQLCHAR *server, SQLSMALLINT server_length, SQLCHAR *user,
                     SQLSMALLINT user_length, SQLCHAR *authentication, SQLSMALLINT authentication_length);
SQLRETURN SQLDisconnect(SQLHDBC dbc);
SQLRETURN SQLSetConnectAttr(SQLHDBC dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length);
SQLRETURN SQLGetConnectAttr(SQLHDBC dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER buffer_length,
                            SQLINTEGER *length);
SQLRETURN SQLGetInfo(SQLHDBC dbc, SQLUSMALLINT type, SQLPOINTER value, SQLSMALLINT buffer_length,
                     SQLSMALLINT *length);
SQLRETURN SQLGetFunctions(SQLHDBC dbc, SQLUSMALLINT function, SQLUSMALLINT *supported);
/* Commit or roll back: handle_type ENV (every connection) or DBC. */
SQLRETURN SQLEndTran(SQLSMALLINT handle_type, SQLHANDLE handle, SQLSMALLINT completion);

SQLRETURN SQLPrepare(SQLHSTMT stmt, SQLCHAR *text, SQLINTEGER length);
SQLRETURN SQLExecute(SQLHSTMT stmt);
SQLRETURN SQLExecDirect(SQLHSTMT stmt, SQLCHAR *text, SQLINTEGER length);
SQLRETURN SQLNumParams(SQLHSTMT stmt, SQLSMALLINT *count);
/* Input parameters: the buffer is read at each SQLExecute; length_or_indicator
 * gives its octet length, SQL_NTS or SQL_NULL_DATA (NULL means SQL_NTS for
 * SQL_C_CHAR, the fixed size otherwise). */
SQLRETURN SQLBindParameter(SQLHSTMT stmt, SQLUSMALLINT number, SQLSMALLINT direction, SQLSMALLINT value_type,
                           SQLSMALLINT parameter_type, SQLUINTEGER column_size, SQLSMALLINT decimal_digits,
                           SQLPOINTER value, SQLINTEGER buffer_length, SQLINTEGER *length_or_indicator);
SQLRETURN SQLNumResultCols(SQLHSTMT stmt, SQLSMALLINT *count);
SQLRETURN SQLDescribeCol(SQLHSTMT stmt, SQLUSMALLINT column, SQLCHAR *name, SQLSMALLINT buffer_length,
                         SQLSMALLINT *name_length, SQLSMALLINT *data_type, SQLUINTEGER *column_size,
                         SQLSMALLINT *decimal_digits, SQLSMALLINT *nullable);
SQLRETURN SQLColAttribute(SQLHSTMT stmt, SQLUSMALLINT column, SQLUSMALLINT field, SQLPOINTER character,
                          SQLSMALLINT buffer_length, SQLSMALLINT *string_length, SQLPOINTER numeric);
SQLRETURN SQLBindCol(SQLHSTMT stmt, SQLUSMALLINT column, SQLSMALLINT target_type, SQLPOINTER target,
                     SQLINTEGER buffer_length, SQLINTEGER *length_or_indicator);
SQLRETURN SQLFetch(SQLHSTMT stmt);
SQLRETURN SQLFetchScroll(SQLHSTMT stmt, SQLSMALLINT orientation, SQLINTEGER offset);
/* Successive calls on one character or binary column return its next
 * piece; SQL_NO_DATA once it has all been returned. */
SQLRETURN SQLGetData(SQLHSTMT stmt, SQLUSMALLINT column, SQLSMALLINT target_type, SQLPOINTER target,
                     SQLINTEGER buffer_length, SQLINTEGER *length_or_indicator);
/* Rows a data change affected; -1 for other statements. */
SQLRETURN SQLRowCount(SQLHSTMT stmt, SQLINTEGER *count);
SQLRETURN SQLMoreResults(SQLHSTMT stmt);
SQLRETURN SQLCloseCursor(SQLHSTMT stmt);
SQLRETURN SQLCancel(SQLHSTMT stmt);
SQLRETURN SQLSetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length);
SQLRETURN SQLGetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER buffer_length,
                         SQLINTEGER *length);

/* Catalog functions: result sets over information_schema. Arguments are
 * search patterns (% and _); NULL matches everything. */
SQLRETURN SQLTables(SQLHSTMT stmt, SQLCHAR *catalog, SQLSMALLINT catalog_length, SQLCHAR *schema,
                    SQLSMALLINT schema_length, SQLCHAR *table, SQLSMALLINT table_length, SQLCHAR *types,
                    SQLSMALLINT types_length);
SQLRETURN SQLColumns(SQLHSTMT stmt, SQLCHAR *catalog, SQLSMALLINT catalog_length, SQLCHAR *schema,
                     SQLSMALLINT schema_length, SQLCHAR *table, SQLSMALLINT table_length, SQLCHAR *column,
                     SQLSMALLINT column_length);
SQLRETURN SQLPrimaryKeys(SQLHSTMT stmt, SQLCHAR *catalog, SQLSMALLINT catalog_length, SQLCHAR *schema,
                         SQLSMALLINT schema_length, SQLCHAR *table, SQLSMALLINT table_length);

SQLRETURN SQLGetDiagRec(SQLSMALLINT handle_type, SQLHANDLE handle, SQLSMALLINT record, SQLCHAR *sqlstate,
                        SQLINTEGER *native, SQLCHAR *message, SQLSMALLINT buffer_length,
                        SQLSMALLINT *message_length);
SQLRETURN SQLGetDiagField(SQLSMALLINT handle_type, SQLHANDLE handle, SQLSMALLINT record, SQLSMALLINT field,
                          SQLPOINTER value, SQLSMALLINT buffer_length, SQLSMALLINT *length);
/* The deprecated form: the most specific handle's next record. */
SQLRETURN SQLError(SQLHENV env, SQLHDBC dbc, SQLHSTMT stmt, SQLCHAR *sqlstate, SQLINTEGER *native,
                   SQLCHAR *message, SQLSMALLINT buffer_length, SQLSMALLINT *message_length);

#ifdef __cplusplus
}
#endif
#endif
