#ifndef DSADB_CIPHER_H
#define DSADB_CIPHER_H

#include "snapshot.h"

/* cipher.c: ChaCha20 and Poly1305 as RFC 8439 defines them, their AEAD,
 * and the encrypted page layer of an encrypted store.
 *
 * A page of DB_PAGE_BYTES is kept as DB_CIPHER_PAGE bytes: the page
 * encrypted, then a trailer of its nonce (12 bytes, fresh at every write),
 * its tag (16) and the generation of the key that sealed it (4). The tag
 * covers the store member, the page's number and the generation, so a
 * page moved to another place or file fails as a damaged one does. */
#define DB_CIPHER_KEY 32
#define DB_CIPHER_NONCE 12
#define DB_CIPHER_TAG 16
#define DB_CIPHER_TRAILER 32
#define DB_CIPHER_PAGE (DB_PAGE_BYTES + DB_CIPHER_TRAILER)
#define DB_KEYS_NAME "dsadb.keys"
#define DB_KEYS_BYTES 128
/* PBKDF2-HMAC-SHA-256 rounds for a passphrase when none are given. */
#define DB_CIPHER_ITERATIONS 256000UL

/* The members a page's tag names. */
enum { DB_MEMBER_DATA = 1, DB_MEMBER_LOG = 2, DB_MEMBER_INDEX = 3, DB_MEMBER_HEAP = 4, DB_MEMBER_TAIL = 5,
       DB_MEMBER_UNDO = 6, DB_MEMBER_RUN = 7 };

void db_chacha20(const unsigned char key[32], const unsigned char nonce[12], unsigned long counter,
                 const unsigned char *in, unsigned char *out, size_t n);
void db_poly1305(const unsigned char key[32], const unsigned char *m, size_t n, unsigned char tag[16]);
void db_aead_seal(const unsigned char key[32], const unsigned char nonce[12], const unsigned char *aad,
                  size_t aad_size, const unsigned char *in, unsigned char *out, size_t n, unsigned char tag[16]);
/* 1 and the plaintext in out when the tag holds; 0 and out untouched. */
int db_aead_open(const unsigned char key[32], const unsigned char nonce[12], const unsigned char *aad,
                 size_t aad_size, const unsigned char *in, unsigned char *out, size_t n,
                 const unsigned char tag[16]);
/* n bytes from the system's source of randomness: 1, or 0 without one. */
int db_random_bytes(unsigned char *out, size_t n);
void db_wipe(void *p, size_t n);

/* An encrypted store's keys: its own random key, wrapped in dsadb.keys
 * by a key derived from the passphrase. */
typedef struct db_keyring db_keyring_t;
/* A new store's keys, written to dsadb.keys in dir (synced). */
db_keyring_t *db_keyring_create(db_t *db, int dir, const unsigned char *pass, size_t size,
                                unsigned long iterations);
/* An existing store's: NULL with db's error set (DB_DENIED: the key does
 * not open it; DB_CORRUPT: the file is damaged). */
db_keyring_t *db_keyring_open(db_t *db, int dir, const unsigned char *pass, size_t size);
/* The same from a key file's DB_KEYS_BYTES bytes, read elsewhere. */
db_keyring_t *db_keyring_unwrap(db_t *db, const unsigned char *file, const unsigned char *pass, size_t size);
/* The key file's bytes as the keys last wrote them. */
const unsigned char *db_keyring_file(const db_keyring_t *k);
/* The same keys again (a base backup's copy is sealed with them), and
 * written to dir's dsadb.keys when dir is not negative. */
db_keyring_t *db_keyring_copy(db_t *db, const db_keyring_t *from, int dir);
/* A key that lives as long as the process: temporary files. */
db_keyring_t *db_keyring_ephemeral(db_t *db);
/* A new passphrase for the same key, dsadb.keys replaced atomically. */
db_status_t db_keyring_rewrap(db_t *db, db_keyring_t *k, int dir, const unsigned char *pass, size_t size,
                              unsigned long iterations);
/* Temporary files, sealed under a store's keys with no tag: a fresh nonce
 * for each file (1, or 0 without randomness), then the bytes at each
 * offset XORed with ChaCha20's stream there (64-byte blocks, counter
 * offset / 64). A file's bytes are each sealed once per nonce: what is
 * written again at an offset takes another nonce. */
int db_keyring_nonce(db_keyring_t *k, unsigned char nonce[12]);
void db_keyring_block(const db_keyring_t *k, const unsigned char nonce[12], unsigned long counter,
                      unsigned char out[64]);
void db_keyring_stream(const db_keyring_t *k, const unsigned char nonce[12], unsigned long offset,
                       unsigned char *data, size_t n);
/* Whether the store's file holds these keys (the same key and wrapping). */
/* The keys' check value (sixteen bytes of a nonce nothing else uses): the
 * same for the keys of a store and its copies, which a file sealed with
 * them names so that another key is told from damage. */
void db_keyring_check(const db_keyring_t *k, unsigned char out[16]);
/* n bytes of in sealed under the keys with aad (RFC 8439), a chunk of at
 * most 4096 bytes at a time given to put (a nonzero answer stops it);
 * trailer gets the nonce and the tag. 1 when every chunk went, else 0. */
int db_keyring_seal_chunks(db_keyring_t *k, const unsigned char *aad, size_t aad_size, const unsigned char *in,
                           size_t n, int (*put)(void *user, const unsigned char *chunk, size_t size), void *user,
                           unsigned char trailer[DB_CIPHER_NONCE + DB_CIPHER_TAG]);
/* buf's n bytes, sealed by db_keyring_seal_chunks, opened in place: 1, or
 * 0 (buf unchanged) when the tag does not hold. */
int db_keyring_open_record(const db_keyring_t *k, const unsigned char *aad, size_t aad_size, unsigned char *buf,
                           size_t n, const unsigned char trailer[DB_CIPHER_NONCE + DB_CIPHER_TAG]);
int db_keyring_matches(const db_keyring_t *k, int dir);
unsigned long db_keyring_failures(const db_keyring_t *k);
unsigned long db_keyring_iterations(const db_keyring_t *k);
void db_keyring_free(db_t *db, db_keyring_t *k);

/* A store of pages DB_CIPHER_TRAILER bytes narrower than inner's (a
 * store's DB_PAGE_BYTES over DB_CIPHER_PAGE); it takes inner over
 * (closing it closes inner). A page that fails its tag reads as 0xA5
 * bytes, which no page format accepts, and is counted; an unwritten one
 * (a trailer of zeros) reads as zeros. */
db_status_t db_cipher_store(db_t *db, ds_page_store_t *store, ds_page_store_t *inner, db_keyring_t *keys,
                            unsigned member);
/* A store of page_size pages on a private temporary file (heap.c),
 * unlinked once open and sealed under a key of its own (*keys, else
 * NULL) when the database is encrypted: close it, then free the key. */
db_status_t db_private_store(db_t *db, size_t page_size, unsigned member, ds_page_store_t *store,
                             db_keyring_t **keys);
/* A page of store read into buf, which has DB_CIPHER_TRAILER bytes more
 * than the page: a sealed store's is opened in place, without the keys'
 * shared page; any other store's is read as it is. */
ds_status_t db_cipher_read_into(ds_page_store_t *store, unsigned long page, unsigned char *buf);
/* Physical page 0 of a file of this member, opened: 1, or 0 if it does
 * not open. */
int db_cipher_first_page(db_keyring_t *keys, int fd, unsigned member, unsigned char *out);
/* Physical block index of a file sealed in blocks of size bytes, read
 * into scratch (size + DB_CIPHER_TRAILER bytes) and opened into out. */
int db_cipher_block(db_keyring_t *keys, int fd, unsigned member, unsigned long index, size_t size,
                    unsigned char *scratch, unsigned char *out);

/* live.c: the store's keys (NULL: plain or not live), and a base
 * backup's directory opened sealed like its source or under config's key. */
db_keyring_t *db_store_keys(const db_t *db);
db_status_t db_open_backup_store(const char *path, const db_keyring_t *keys, int compress,
                                 const db_config_t *config, int existing, db_t **out);

#endif
