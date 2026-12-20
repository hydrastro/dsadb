/* SQL/CLI routines over DSA DB: handles, parameters, columns, pieces,
 * conversions, diagnostics, transactions, catalog functions and a live
 * directory across connections. */
#define _POSIX_C_SOURCE 200809L
#include "sqlcli.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;

#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "sqlcli.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

/* The handle's first diagnostic's SQLSTATE. */
static const char *state(SQLSMALLINT type, SQLHANDLE handle)
{
    static SQLCHAR code[6];
    SQLINTEGER native;
    SQLCHAR message[SQL_MAX_MESSAGE_LENGTH];
    SQLSMALLINT length;
    if (SQLGetDiagRec(type, handle, 1, code, &native, message, sizeof(message), &length) != SQL_SUCCESS)
        return "";
    return (const char *)code;
}

static void run(SQLHSTMT stmt, const char *sql)
{
    SQLRETURN rc;
    rc = SQLExecDirect(stmt, (SQLCHAR *)sql, SQL_NTS);
    if (!SQL_SUCCEEDED(rc)) {
        fprintf(stderr, "%s: %s\n", sql, state(SQL_HANDLE_STMT, stmt));
        exit(EXIT_FAILURE);
    }
    SQLFreeStmt(stmt, SQL_CLOSE);
}

static long count_rows(SQLHSTMT stmt, const char *sql)
{
    SQLINTEGER n, indicator;
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)sql, SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS);
    CHECK(SQLGetData(stmt, 1, SQL_C_INTEGER, &n, 0, &indicator) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLCloseCursor(stmt) == SQL_SUCCESS);
    return n;
}

static void handles(void)
{
    SQLHENV env;
    SQLHDBC dbc;
    SQLHSTMT stmt;
    SQLUSMALLINT supported, all[100];
    SQLCHAR text[64];
    SQLSMALLINT length;
    SQLINTEGER version;
    CHECK(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env) == SQL_SUCCESS);
    CHECK(SQLSetEnvAttr(env, 200, (SQLPOINTER)3, 0) == SQL_SUCCESS);
    CHECK(SQLGetEnvAttr(env, 200, &version, 0, NULL) == SQL_SUCCESS && version == 3);
    CHECK(SQLSetEnvAttr(env, 4242, NULL, 0) == SQL_ERROR && !strcmp(state(SQL_HANDLE_ENV, env), "HY092"));
    CHECK(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc) == SQL_SUCCESS);
    /* Statements need a connection. */
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_DBC, dbc), "08003"));
    CHECK(SQLConnect(dbc, (SQLCHAR *)":memory:", SQL_NTS, NULL, 0, NULL, 0) == SQL_SUCCESS);
    CHECK(SQLConnect(dbc, (SQLCHAR *)":memory:", SQL_NTS, NULL, 0, NULL, 0) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_DBC, dbc), "08002"));
    CHECK(SQLGetInfo(dbc, SQL_DBMS_NAME, text, sizeof(text), &length) == SQL_SUCCESS);
    CHECK(!strcmp((char *)text, "DSA DB") && length == 6);
    CHECK(SQLGetInfo(dbc, SQL_DBMS_VER, text, 3, &length) == SQL_SUCCESS_WITH_INFO && strlen((char *)text) == 2);
    CHECK(!strcmp(state(SQL_HANDLE_DBC, dbc), "01004"));
    CHECK(SQLGetFunctions(dbc, SQL_API_SQLFETCH, &supported) == SQL_SUCCESS && supported == SQL_TRUE);
    CHECK(SQLGetFunctions(dbc, 999, &supported) == SQL_SUCCESS && supported == SQL_FALSE);
    CHECK(SQLGetFunctions(dbc, SQL_API_ALL_FUNCTIONS, all) == SQL_SUCCESS);
    CHECK(all[SQL_API_SQLEXECDIRECT] && all[SQL_API_SQLTABLES] && !all[1]);
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    /* Wrong kinds of handles. */
    CHECK(SQLExecDirect(dbc, (SQLCHAR *)"SELECT 1", SQL_NTS) == SQL_INVALID_HANDLE);
    CHECK(SQLFetch(NULL) == SQL_INVALID_HANDLE);
    CHECK(SQLConnect(stmt, NULL, 0, NULL, 0, NULL, 0) == SQL_INVALID_HANDLE);
    CHECK(SQLAllocHandle(SQL_HANDLE_DESC, dbc, &stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_DBC, dbc), "HYC00"));
    /* Freed in order: statements with the connection, connections first. */
    CHECK(SQLFreeHandle(SQL_HANDLE_ENV, env) == SQL_ERROR && !strcmp(state(SQL_HANDLE_ENV, env), "HY010"));
    CHECK(SQLFreeHandle(SQL_HANDLE_DBC, dbc) == SQL_ERROR && !strcmp(state(SQL_HANDLE_DBC, dbc), "HY010"));
    CHECK(SQLDisconnect(dbc) == SQL_SUCCESS);
    CHECK(SQLDisconnect(dbc) == SQL_ERROR && !strcmp(state(SQL_HANDLE_DBC, dbc), "08003"));
    CHECK(SQLFreeHandle(SQL_HANDLE_DBC, dbc) == SQL_SUCCESS);
    CHECK(SQLFreeHandle(SQL_HANDLE_ENV, env) == SQL_SUCCESS);
}

static void parameters_and_columns(SQLHDBC dbc)
{
    SQLHSTMT stmt;
    SQLINTEGER id, id_len, name_len, price_len, day_len, flag_len, blob_len, x_len, count;
    SQLCHAR name[48], price[32], day[32], blob[8];
    SQLDOUBLE x;
    unsigned char flag;
    SQLSMALLINT columns, type, digits, nullable, name_length, params;
    SQLUINTEGER size;
    SQLCHAR label[32];
    SQLINTEGER got_id, got_len, got_name_len;
    SQLCHAR got_name[6];
    SQLDOUBLE got_x;
    int i;
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    run(stmt, "CREATE TABLE item (id INTEGER PRIMARY KEY, name VARCHAR(30) NOT NULL, price DECIMAL(10,2), "
              "day DATE, flag BOOLEAN, data BLOB, x DOUBLE PRECISION)");
    CHECK(SQLPrepare(stmt, (SQLCHAR *)"INSERT INTO item VALUES (?, ?, ?, ?, ?, ?, ?)", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLNumParams(stmt, &params) == SQL_SUCCESS && params == 7);
    CHECK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_INTEGER, SQL_INTEGER, 0, 0, &id, 0, &id_len) == SQL_SUCCESS);
    CHECK(SQLBindParameter(stmt, 2, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 30, 0, name, sizeof(name), &name_len) ==
          SQL_SUCCESS);
    CHECK(SQLBindParameter(stmt, 3, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_DECIMAL, 10, 2, price, sizeof(price), &price_len) ==
          SQL_SUCCESS);
    CHECK(SQLBindParameter(stmt, 4, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_TYPE_DATE, 10, 0, day, sizeof(day), &day_len) ==
          SQL_SUCCESS);
    CHECK(SQLBindParameter(stmt, 5, SQL_PARAM_INPUT, SQL_C_BIT, SQL_BOOLEAN, 1, 0, &flag, 1, &flag_len) == SQL_SUCCESS);
    /* Executing with a parameter unbound is 07002. */
    CHECK(SQLExecute(stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "07002"));
    CHECK(SQLBindParameter(stmt, 6, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_BLOB, 8, 0, blob, sizeof(blob), &blob_len) ==
          SQL_SUCCESS);
    CHECK(SQLBindParameter(stmt, 7, SQL_PARAM_INPUT, SQL_C_DOUBLE, SQL_DOUBLE, 0, 0, &x, 0, &x_len) == SQL_SUCCESS);
    /* The buffers are read at each execution. */
    for (i = 1; i <= 5; i++) {
        id = i; id_len = 0;
        sprintf((char *)name, "item number %d", i); name_len = SQL_NTS;
        sprintf((char *)price, "%d.25", i * 10); price_len = SQL_NTS;
        sprintf((char *)day, "2026-01-0%d", i); day_len = SQL_NTS;
        flag = (unsigned char)(i % 2); flag_len = 1;
        memcpy(blob, "\x01\xab\x00\xff", 4); blob_len = i % 2 ? 4 : SQL_NULL_DATA;
        x = i / 4.0; x_len = i == 3 ? SQL_NULL_DATA : 0;
        CHECK(SQLExecute(stmt) == SQL_SUCCESS);
        CHECK(SQLRowCount(stmt, &count) == SQL_SUCCESS && count == 1);
    }
    /* Engine errors come with their SQLSTATE: a duplicate key. */
    id = 1;
    CHECK(SQLExecute(stmt) == SQL_ERROR && !strncmp(state(SQL_HANDLE_STMT, stmt), "23", 2));
    /* A character value that is no integer. */
    CHECK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_INTEGER, 0, 0, (SQLCHAR *)"12x", 0, NULL) ==
          SQL_SUCCESS);
    CHECK(SQLExecute(stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "22018"));
    CHECK(SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_INTEGER, 0, 0, (SQLCHAR *)" 6 ", 0, NULL) ==
          SQL_SUCCESS);
    name_len = SQL_NULL_DATA;
    CHECK(SQLExecute(stmt) == SQL_ERROR && !strncmp(state(SQL_HANDLE_STMT, stmt), "23", 2));
    CHECK(SQLFreeStmt(stmt, SQL_RESET_PARAMS) == SQL_SUCCESS);
    CHECK(SQLExecute(stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "07002"));

    /* Columns bound to buffers, truncation reported per row. */
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"SELECT id, name, x FROM item ORDER BY id", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLNumResultCols(stmt, &columns) == SQL_SUCCESS && columns == 3);
    CHECK(SQLDescribeCol(stmt, 2, label, sizeof(label), &name_length, &type, &size, &digits, &nullable) == SQL_SUCCESS);
    CHECK(!strcmp((char *)label, "name") && name_length == 4 && type == SQL_VARCHAR);
    CHECK(SQLDescribeCol(stmt, 1, label, sizeof(label), &name_length, &type, &size, &digits, &nullable) == SQL_SUCCESS);
    CHECK(type == SQL_INTEGER && size == 10);
    CHECK(SQLDescribeCol(stmt, 4, label, sizeof(label), NULL, NULL, NULL, NULL, NULL) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "07009"));
    CHECK(SQLColAttribute(stmt, 3, SQL_DESC_TYPE, NULL, 0, NULL, &count) == SQL_SUCCESS && count == SQL_DOUBLE);
    CHECK(SQLColAttribute(stmt, 0, SQL_DESC_COUNT, NULL, 0, NULL, &count) == SQL_SUCCESS && count == 3);
    CHECK(SQLColAttribute(stmt, 1, SQL_DESC_NAME, label, sizeof(label), &name_length, NULL) == SQL_SUCCESS);
    CHECK(!strcmp((char *)label, "id"));
    CHECK(SQLBindCol(stmt, 1, SQL_C_INTEGER, &got_id, 0, &got_len) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 2, SQL_C_CHAR, got_name, sizeof(got_name), &got_name_len) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 3, SQL_C_DOUBLE, &got_x, 0, &x_len) == SQL_SUCCESS);
    for (i = 1; i <= 5; i++) {
        CHECK(SQLFetch(stmt) == SQL_SUCCESS_WITH_INFO && !strcmp(state(SQL_HANDLE_STMT, stmt), "01004"));
        CHECK(got_id == i && got_len == (SQLINTEGER)sizeof(SQLINTEGER));
        CHECK(!strcmp((char *)got_name, "item ") && got_name_len == (i < 10 ? 13 : 14));
        if (i == 3) CHECK(x_len == SQL_NULL_DATA);
        else CHECK(x_len == (SQLINTEGER)sizeof(SQLDOUBLE) && got_x == i / 4.0);
    }
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    /* A cursor stays open until closed. */
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"SELECT 1", SQL_NTS) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "24000"));
    CHECK(SQLCloseCursor(stmt) == SQL_SUCCESS);
    CHECK(SQLCloseCursor(stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "24000"));
    CHECK(SQLFetch(stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "24000"));
    CHECK(SQLFreeStmt(stmt, SQL_UNBIND) == SQL_SUCCESS);
    CHECK(SQLMoreResults(stmt) == SQL_NO_DATA);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

/* A procedure's result sets (T471), one after another. */
static void result_sets(SQLHDBC dbc)
{
    SQLHSTMT stmt;
    SQLINTEGER n, length;
    SQLCHAR text[16];
    SQLSMALLINT columns;
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    run(stmt, "CREATE TABLE rs (k INTEGER, v VARCHAR(10))");
    run(stmt, "INSERT INTO rs VALUES (1, 'one'), (2, 'two'), (3, 'three')");
    run(stmt, "CREATE PROCEDURE two_sets(IN lo INTEGER) DYNAMIC RESULT SETS 2 BEGIN "
              "DECLARE a CURSOR WITH RETURN FOR SELECT k FROM rs WHERE k >= lo ORDER BY k; "
              "DECLARE b CURSOR WITH RETURN FOR SELECT v, k FROM rs ORDER BY k DESC; "
              "OPEN a; OPEN b; END");
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"CALL two_sets(2)", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLNumResultCols(stmt, &columns) == SQL_SUCCESS && columns == 1);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS);
    CHECK(SQLGetData(stmt, 1, SQL_C_INTEGER, &n, 0, &length) == SQL_SUCCESS && n == 2);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS);
    CHECK(SQLGetData(stmt, 1, SQL_C_INTEGER, &n, 0, &length) == SQL_SUCCESS && n == 3);
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLMoreResults(stmt) == SQL_SUCCESS);
    CHECK(SQLNumResultCols(stmt, &columns) == SQL_SUCCESS && columns == 2);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS);
    CHECK(SQLGetData(stmt, 1, SQL_C_CHAR, text, sizeof(text), &length) == SQL_SUCCESS &&
          !strcmp((char *)text, "three") && length == 5);
    /* The rest of a result set is skipped. */
    CHECK(SQLMoreResults(stmt) == SQL_NO_DATA);
    CHECK(SQLFetch(stmt) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "24000"));
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"CALL two_sets(9)", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLMoreResults(stmt) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS);
    /* Closing the cursor discards the results not yet read. */
    CHECK(SQLCloseCursor(stmt) == SQL_SUCCESS);
    CHECK(SQLMoreResults(stmt) == SQL_NO_DATA);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

static void get_data(SQLHDBC dbc)
{
    SQLHSTMT stmt;
    SQLCHAR piece[11], hex[16], text[64];
    SQLINTEGER length, value;
    SQLSMALLINT small;
    SQLDOUBLE d;
    SQLREAL r;
    unsigned char bit;
    char whole[200];
    SQLRETURN rc;
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"SELECT REPEAT('abcdefghij', 4) || 'xyz', data, price, flag, NULL, "
                        "CAST('12.5' AS DECIMAL(4,1)), 'not a number', 70000, day, data, price, price, flag "
                        "FROM item WHERE id = 1",
                        SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS);
    /* A long value in pieces, then SQL_NO_DATA. */
    whole[0] = '\0';
    while ((rc = SQLGetData(stmt, 1, SQL_C_CHAR, piece, sizeof(piece), &length)) != SQL_NO_DATA) {
        CHECK(SQL_SUCCEEDED(rc));
        CHECK(length == (SQLINTEGER)(43 - strlen(whole)));
        strcat(whole, (char *)piece);
    }
    CHECK(!strcmp(whole, "abcdefghijabcdefghijabcdefghijabcdefghijxyz"));
    /* Octets as hexadecimal characters, or as octets. A column read to
     * its end stays read. */
    CHECK(SQLGetData(stmt, 2, SQL_C_CHAR, hex, sizeof(hex), &length) == SQL_SUCCESS);
    CHECK(!strcmp((char *)hex, "01AB00FF") && length == 8);
    CHECK(SQLGetData(stmt, 2, SQL_C_CHAR, hex, sizeof(hex), &length) == SQL_NO_DATA);
    CHECK(SQLGetData(stmt, 2, SQL_C_BINARY, hex, sizeof(hex), &length) == SQL_NO_DATA);
    CHECK(SQLGetData(stmt, 10, SQL_C_BINARY, hex, 3, &length) == SQL_SUCCESS_WITH_INFO);
    CHECK(length == 4 && !memcmp(hex, "\x01\xab\x00", 3));
    CHECK(SQLGetData(stmt, 10, SQL_C_BINARY, hex, sizeof(hex), &length) == SQL_SUCCESS);
    CHECK(length == 1 && hex[0] == 0xff);
    /* Numbers to text and to numbers. */
    CHECK(SQLGetData(stmt, 3, SQL_C_CHAR, text, sizeof(text), &length) == SQL_SUCCESS && !strcmp((char *)text, "10.25"));
    CHECK(SQLGetData(stmt, 3, SQL_C_DOUBLE, &d, 0, &length) == SQL_NO_DATA);
    CHECK(SQLGetData(stmt, 11, SQL_C_DOUBLE, &d, 0, &length) == SQL_SUCCESS && d == 10.25);
    CHECK(SQLGetData(stmt, 12, SQL_C_REAL, &r, 0, &length) == SQL_SUCCESS && r == 10.25f);
    CHECK(SQLGetData(stmt, 4, SQL_C_BIT, &bit, 0, &length) == SQL_SUCCESS && bit == 1);
    CHECK(SQLGetData(stmt, 13, SQL_C_CHAR, text, sizeof(text), &length) == SQL_SUCCESS && !strcmp((char *)text, "TRUE"));
    /* NULL needs an indicator. */
    CHECK(SQLGetData(stmt, 5, SQL_C_INTEGER, &value, 0, &length) == SQL_SUCCESS && length == SQL_NULL_DATA);
    CHECK(SQLGetData(stmt, 5, SQL_C_INTEGER, &value, 0, NULL) == SQL_NO_DATA);
    CHECK(SQLGetData(stmt, 1, SQL_C_INTEGER, &value, 0, NULL) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "22018"));
    CHECK(SQLGetData(stmt, 5, SQL_C_CHAR, text, sizeof(text), NULL) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "22002"));
    /* A fraction cut off is 01S07; a value out of range 22003. */
    CHECK(SQLGetData(stmt, 6, SQL_C_INTEGER, &value, 0, &length) == SQL_SUCCESS_WITH_INFO && value == 12);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "01S07"));
    CHECK(SQLGetData(stmt, 7, SQL_C_DOUBLE, &d, 0, &length) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "22018"));
    CHECK(SQLGetData(stmt, 8, SQL_C_SMALLINT, &small, 0, &length) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "22003"));
    CHECK(SQLGetData(stmt, 8, SQL_C_INTEGER, &value, 0, &length) == SQL_SUCCESS && value == 70000);
    CHECK(SQLGetData(stmt, 9, SQL_C_CHAR, text, sizeof(text), &length) == SQL_SUCCESS);
    CHECK(!strcmp((char *)text, "2026-01-01"));
    CHECK(SQLGetData(stmt, 14, SQL_C_CHAR, text, sizeof(text), &length) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "07009"));
    CHECK(SQLFetchScroll(stmt, SQL_FETCH_PRIOR, 0) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, stmt), "HY106"));
    CHECK(SQLFetchScroll(stmt, SQL_FETCH_NEXT, 0) == SQL_NO_DATA);
    CHECK(SQLGetData(stmt, 1, SQL_C_CHAR, text, sizeof(text), &length) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_STMT, stmt), "24000"));
    CHECK(SQLFreeStmt(stmt, SQL_CLOSE) == SQL_SUCCESS);
    /* Many rows cross the engine's batches. */
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"SELECT value FROM generate_series(1, 1000)", SQL_NTS) == SQL_SUCCESS);
    for (value = 1; value <= 1000; value++) {
        SQLINTEGER got;
        CHECK(SQLFetch(stmt) == SQL_SUCCESS);
        CHECK(SQLGetData(stmt, 1, SQL_C_DEFAULT, &got, 0, &length) == SQL_SUCCESS && got == value);
    }
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

static void diagnostics(SQLHENV env, SQLHDBC dbc)
{
    SQLHSTMT stmt;
    SQLCHAR code[6], message[SQL_MAX_MESSAGE_LENGTH], small[8];
    SQLINTEGER native, number;
    SQLSMALLINT length;
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"SELEKT 1", SQL_NTS) == SQL_ERROR);
    CHECK(SQLGetDiagRec(SQL_HANDLE_STMT, stmt, 1, code, &native, message, sizeof(message), &length) == SQL_SUCCESS);
    CHECK(!strncmp((char *)code, "42", 2) && native < 0 && length > 0 && (size_t)length == strlen((char *)message));
    CHECK(SQLGetDiagRec(SQL_HANDLE_STMT, stmt, 2, code, &native, message, sizeof(message), &length) == SQL_NO_DATA);
    CHECK(SQLGetDiagRec(SQL_HANDLE_STMT, stmt, 1, code, &native, small, sizeof(small), &length) ==
          SQL_SUCCESS_WITH_INFO && strlen((char *)small) == 7);
    CHECK(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 0, SQL_DIAG_NUMBER, &number, 0, NULL) == SQL_SUCCESS && number == 1);
    CHECK(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 1, SQL_DIAG_SQLSTATE, code, sizeof(code), &length) == SQL_SUCCESS);
    CHECK(!strncmp((char *)code, "42", 2) && length == 5);
    CHECK(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 1, SQL_DIAG_NATIVE, &number, 0, NULL) == SQL_SUCCESS && number == native);
    /* SQLError hands each record out once. */
    CHECK(SQLError(env, dbc, stmt, code, &native, message, sizeof(message), &length) == SQL_SUCCESS);
    CHECK(SQLError(env, dbc, stmt, code, &native, message, sizeof(message), &length) == SQL_NO_DATA);
    /* The next call clears them. */
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"SELECT 1", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLGetDiagField(SQL_HANDLE_STMT, stmt, 0, SQL_DIAG_NUMBER, &number, 0, NULL) == SQL_SUCCESS && number == 0);
    CHECK(SQLRowCount(stmt, &number) == SQL_SUCCESS && number == -1);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

static void transactions(SQLHENV env, SQLHDBC dbc)
{
    SQLHSTMT stmt, other;
    SQLUINTEGER mode;
    SQLINTEGER n;
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    CHECK(SQLGetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, &mode, 0, NULL) == SQL_SUCCESS && mode == SQL_AUTOCOMMIT_ON);
    CHECK(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0) == SQL_SUCCESS);
    CHECK(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)7, 0) == SQL_ERROR);
    run(stmt, "INSERT INTO item (id, name) VALUES (10, 'ten')");
    CHECK(count_rows(stmt, "SELECT COUNT(*) FROM item") == 6);
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK) == SQL_SUCCESS);
    CHECK(count_rows(stmt, "SELECT COUNT(*) FROM item") == 5);
    run(stmt, "INSERT INTO item (id, name) VALUES (11, 'eleven')");
    /* An open transaction keeps the connection. */
    CHECK(SQLDisconnect(dbc) == SQL_ERROR && !strcmp(state(SQL_HANDLE_DBC, dbc), "25000"));
    CHECK(SQLEndTran(SQL_HANDLE_ENV, env, SQL_COMMIT) == SQL_SUCCESS);
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, 9) == SQL_ERROR && !strcmp(state(SQL_HANDLE_DBC, dbc), "HY012"));
    CHECK(count_rows(stmt, "SELECT COUNT(*) FROM item") == 6);
    /* Statements that control transactions run as written. */
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT) == SQL_SUCCESS);
    run(stmt, "SET TRANSACTION READ ONLY");
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"DELETE FROM item", SQL_NTS) == SQL_ERROR);
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK) == SQL_SUCCESS);
    run(stmt, "START TRANSACTION");
    run(stmt, "DELETE FROM item WHERE id = 11");
    /* Turning autocommit on commits; a cursor closes with the transaction. */
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &other) == SQL_SUCCESS);
    CHECK(SQLExecDirect(other, (SQLCHAR *)"SELECT id FROM item", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_ON, 0) == SQL_SUCCESS);
    CHECK(SQLFetch(other) == SQL_ERROR && !strcmp(state(SQL_HANDLE_STMT, other), "24000"));
    CHECK(count_rows(stmt, "SELECT COUNT(*) FROM item") == 5);
    CHECK(SQLRowCount(stmt, &n) == SQL_SUCCESS && n == -1);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, other) == SQL_SUCCESS);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

static void catalog(SQLHDBC dbc)
{
    SQLHSTMT stmt;
    SQLCHAR table[64], type[32], column[64], type_name[64];
    SQLINTEGER length, data_type, nullable, position, key_seq;
    int rows;
    CHECK(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt) == SQL_SUCCESS);
    run(stmt, "CREATE VIEW cheap AS SELECT id, name FROM item WHERE price < 30");
    CHECK(SQLTables(stmt, NULL, 0, NULL, 0, NULL, 0, NULL, 0) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 3, SQL_C_CHAR, table, sizeof(table), &length) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 4, SQL_C_CHAR, type, sizeof(type), &length) == SQL_SUCCESS);
    rows = 0;
    while (SQLFetch(stmt) == SQL_SUCCESS) {
        if (!strcmp((char *)table, "item")) { CHECK(!strcmp((char *)type, "TABLE")); rows++; }
        if (!strcmp((char *)table, "cheap")) { CHECK(!strcmp((char *)type, "VIEW")); rows++; }
    }
    CHECK(rows == 2);
    CHECK(SQLCloseCursor(stmt) == SQL_SUCCESS);
    CHECK(SQLTables(stmt, NULL, 0, (SQLCHAR *)"public", SQL_NTS, (SQLCHAR *)"%", SQL_NTS,
                    (SQLCHAR *)"'VIEW'", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && !strcmp((char *)table, "cheap") && !strcmp((char *)type, "VIEW"));
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLCloseCursor(stmt) == SQL_SUCCESS);
    CHECK(SQLTables(stmt, NULL, 0, NULL, 0, (SQLCHAR *)"it%", SQL_NTS, (SQLCHAR *)"TABLE, VIEW", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && !strcmp((char *)table, "item"));
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLFreeStmt(stmt, SQL_CLOSE) == SQL_SUCCESS && SQLFreeStmt(stmt, SQL_UNBIND) == SQL_SUCCESS);
    /* Columns in order, with ISO type codes. */
    CHECK(SQLColumns(stmt, NULL, 0, NULL, 0, (SQLCHAR *)"item", SQL_NTS, NULL, 0) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 4, SQL_C_CHAR, column, sizeof(column), &length) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 5, SQL_C_INTEGER, &data_type, 0, &length) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 6, SQL_C_CHAR, type_name, sizeof(type_name), &length) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 11, SQL_C_INTEGER, &nullable, 0, &length) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 17, SQL_C_INTEGER, &position, 0, &length) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && !strcmp((char *)column, "id") && data_type == SQL_INTEGER);
    CHECK(nullable == SQL_NO_NULLS && position == 1);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && !strcmp((char *)column, "name") && data_type == SQL_VARCHAR);
    CHECK(!strcmp((char *)type_name, "character varying") && nullable == SQL_NO_NULLS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && data_type == SQL_DECIMAL && nullable == SQL_NULLABLE);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && data_type == SQL_TYPE_DATE);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && data_type == SQL_BOOLEAN);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && data_type == SQL_BLOB);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && data_type == SQL_DOUBLE && position == 7);
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLFreeStmt(stmt, SQL_CLOSE) == SQL_SUCCESS && SQLFreeStmt(stmt, SQL_UNBIND) == SQL_SUCCESS);
    run(stmt, "CREATE TABLE pair (a INTEGER, b VARCHAR(5), c INTEGER, PRIMARY KEY (b, a))");
    CHECK(SQLPrimaryKeys(stmt, NULL, 0, NULL, 0, (SQLCHAR *)"pair", SQL_NTS) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 4, SQL_C_CHAR, column, sizeof(column), &length) == SQL_SUCCESS);
    CHECK(SQLBindCol(stmt, 5, SQL_C_INTEGER, &key_seq, 0, &length) == SQL_SUCCESS);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && !strcmp((char *)column, "b") && key_seq == 1);
    CHECK(SQLFetch(stmt) == SQL_SUCCESS && !strcmp((char *)column, "a") && key_seq == 2);
    CHECK(SQLFetch(stmt) == SQL_NO_DATA);
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

/* The SQL and SQL/CLI views must describe the same build default, not a
 * later SET on this connection or a hard-coded SERIALIZABLE value. */
static void default_isolation(SQLHDBC dbc)
{
    SQLHSTMT stmt;
    SQLUINTEGER info, later;
    long metadata;
    CHECK(SQLGetInfo(dbc, SQL_DEFAULT_TXN_ISOLATION, &info, 0, NULL) == SQL_SUCCESS);
    CHECK(SQLAllocStmt(dbc, &stmt) == SQL_SUCCESS);
    metadata = count_rows(stmt, "SELECT integer_value FROM information_schema.sql_implementation_info "
                                "WHERE implementation_info_name = 'DEFAULT TRANSACTION ISOLATION'");
    CHECK(metadata > 0 && (SQLUINTEGER)metadata == info);
    run(stmt, info == SQL_TXN_SERIALIZABLE ?
        "SET default_transaction_isolation TO 'read committed'" :
        "SET default_transaction_isolation TO 'serializable'");
    CHECK(SQLGetInfo(dbc, SQL_DEFAULT_TXN_ISOLATION, &later, 0, NULL) == SQL_SUCCESS);
    CHECK(later == info);
    run(stmt, "RESET default_transaction_isolation");
    CHECK(SQLFreeHandle(SQL_HANDLE_STMT, stmt) == SQL_SUCCESS);
}

static void live(void)
{
    SQLHENV env;
    SQLHDBC dbc, second;
    SQLHSTMT stmt;
    char directory[] = "sqlcli-XXXXXX", server[64];
    CHECK(mkdtemp(directory) != NULL);
    sprintf(server, "live:%s/db", directory);
    CHECK(SQLAllocEnv(&env) == SQL_SUCCESS && SQLAllocConnect(env, &dbc) == SQL_SUCCESS);
    CHECK(SQLConnect(dbc, (SQLCHAR *)server, SQL_NTS, (SQLCHAR *)"user", SQL_NTS, NULL, 0) == SQL_SUCCESS);
    CHECK(SQLAllocStmt(dbc, &stmt) == SQL_SUCCESS);
    run(stmt, "CREATE TABLE kept (k INTEGER PRIMARY KEY, v VARCHAR(10))");
    run(stmt, "INSERT INTO kept VALUES (1, 'one'), (2, 'two')");
    CHECK(SQLSetConnectAttr(dbc, SQL_ATTR_AUTOCOMMIT, (SQLPOINTER)SQL_AUTOCOMMIT_OFF, 0) == SQL_SUCCESS);
    run(stmt, "INSERT INTO kept VALUES (3, 'three')");
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT) == SQL_SUCCESS);
    run(stmt, "INSERT INTO kept VALUES (4, 'four')");
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_ROLLBACK) == SQL_SUCCESS);
    /* A second connection to a held directory is refused. */
    CHECK(SQLAllocConnect(env, &second) == SQL_SUCCESS);
    CHECK(SQLConnect(second, (SQLCHAR *)server, SQL_NTS, NULL, 0, NULL, 0) == SQL_ERROR);
    CHECK(!strcmp(state(SQL_HANDLE_DBC, second), "08001"));
    CHECK(SQLDisconnect(dbc) == SQL_SUCCESS);
    /* Reconnected, and as a read-only reader. */
    CHECK(SQLConnect(dbc, (SQLCHAR *)server + 5, SQL_NTS, NULL, 0, NULL, 0) == SQL_SUCCESS);
    CHECK(SQLAllocStmt(dbc, &stmt) == SQL_SUCCESS);
    CHECK(count_rows(stmt, "SELECT COUNT(*) FROM kept") == 3);
    /* The handle kept autocommit off: the query opened a transaction. */
    CHECK(SQLDisconnect(dbc) == SQL_ERROR && !strcmp(state(SQL_HANDLE_DBC, dbc), "25000"));
    CHECK(SQLEndTran(SQL_HANDLE_DBC, dbc, SQL_COMMIT) == SQL_SUCCESS);
    CHECK(SQLDisconnect(dbc) == SQL_SUCCESS);
    sprintf(server, "reader:%s/db", directory);
    CHECK(SQLConnect(second, (SQLCHAR *)server, SQL_NTS, NULL, 0, NULL, 0) == SQL_SUCCESS);
    CHECK(SQLAllocStmt(second, &stmt) == SQL_SUCCESS);
    CHECK(count_rows(stmt, "SELECT SUM(k) FROM kept") == 6);
    CHECK(SQLExecDirect(stmt, (SQLCHAR *)"DELETE FROM kept", SQL_NTS) == SQL_ERROR);
    CHECK(SQLDisconnect(second) == SQL_SUCCESS);
    CHECK(SQLFreeConnect(second) == SQL_SUCCESS && SQLFreeConnect(dbc) == SQL_SUCCESS && SQLFreeEnv(env) == SQL_SUCCESS);
    sprintf(server, "%s/db/dsadb.pages", directory); CHECK(unlink(server) == 0);
    sprintf(server, "%s/db/dsadb.wal", directory); CHECK(unlink(server) == 0);
    sprintf(server, "%s/db/dsadb.keys", directory); (void)unlink(server);
    sprintf(server, "%s/db/dsadb.ready", directory); CHECK(rmdir(server) == 0);
    sprintf(server, "%s/db", directory); CHECK(rmdir(server) == 0);
    CHECK(rmdir(directory) == 0);
}

int main(void)
{
    SQLHENV env;
    SQLHDBC dbc;
    handles();
    CHECK(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env) == SQL_SUCCESS);
    CHECK(SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc) == SQL_SUCCESS);
    CHECK(SQLConnect(dbc, NULL, 0, NULL, 0, NULL, 0) == SQL_SUCCESS);
    default_isolation(dbc);
    parameters_and_columns(dbc);
    result_sets(dbc);
    get_data(dbc);
    diagnostics(env, dbc);
    transactions(env, dbc);
    catalog(dbc);
    CHECK(SQLDisconnect(dbc) == SQL_SUCCESS);
    CHECK(SQLFreeHandle(SQL_HANDLE_DBC, dbc) == SQL_SUCCESS && SQLFreeHandle(SQL_HANDLE_ENV, env) == SQL_SUCCESS);
    live();
    printf("SQL/CLI checks passed: %d\n", checks);
    return 0;
}
