#ifndef __GLUE_H__
#define __GLUE_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include <stddef.h>
#include <sys/types.h>

/* "#$# git-fat <sha1> <size, %20d>\n" (current, v2) */
enum { GitFatMagic = 74 };
/* "#$# git-fat <sha1>\n" (legacy, v1, GIT_FAT_VERSION=1) */
enum { GitFatMagicV1 = 53 };

static inline int IsFatMagicLen( size_t len ) { return len == GitFatMagic || len == GitFatMagicV1; }

struct rev_info;
struct commit;
struct config_set;
struct git_istream;

const char* SetupGitDirectory();
const char* GetGitDir();
const char* GetGitWorkTree();
/* patterns: NULL-terminated list of pathspecs, or NULL for current directory */
void ParsePathspec( const char* prefix, const char** patterns );

/* Copy everything from in to out. Uses copy_file_range (CoW) on Linux when both are regular
   files, otherwise read/write. Returns 0 on success, -1 on error. */
int CopyFdToFd( int in, int out, uint64_t* copied );

int CheckIfConfigKeyExists( const char* key );
void SetConfigKey( const char* key, const char* val );
int GetConfigKey( const char* key, const char** val );
int GetConfigSetKey( const char* key, const char** val, struct config_set* cs );

struct config_set* NewConfigSet();
void ConfigSetAddFile( struct config_set* cs, const char* file );
void FreeConfigSet( struct config_set* cs );

struct rev_info* NewRevInfo();
void AddRevHead( struct rev_info* revs );
void AddRevAll( struct rev_info* revs );
int AddRev( struct rev_info* revs, const char* rev );
void PrepareRevWalk( struct rev_info* revs );
void FreeRevs( struct rev_info* revs );

struct commit* GetRevision( struct rev_info* revs );
void GetFatObjectsFromRevs( struct rev_info* revs, int nowalk, void(*cb)( char* ) );
void GetObjectsFromRevs( struct rev_info* revs, void(*cb)( char*, size_t ) );
void GetCommitList( struct rev_info* revs, void(*cb)( char* ) );
void GetCommitsForBlobs( struct rev_info* revs, int(*find)( const char* ), void(*add)( const char*, struct commit* ) );
/* Calls cb( path, blob hex sha1 ) for every blob in every commit's tree. Subtrees already seen
   at the same path are skipped. */
void GetBlobPathsFromRevs( struct rev_info* revs, void(*cb)( const char*, const char* ) );

/* Object database / index helpers for index-filter */
void* ReadBlobHex( const char* hex, size_t* size );
/* Streaming blob reader: open returns NULL on error; read returns bytes read, 0 at end, -1 on error */
struct git_istream* OpenBlobStream( const char* hex, size_t* size );
ssize_t ReadBlobStream( struct git_istream* st, char* buf, size_t len );
void CloseBlobStream( struct git_istream* st );
int WriteBlob( const void* buf, size_t size, char hexout[41] );
void IndexLock();
void IndexWrite();
/* Calls cb( name, mode, hex sha1 ) for each stage-0 index entry; cb returns new hex sha1 or NULL */
void IndexReplaceBlobs( const char*(*cb)( const char*, unsigned int, const char* ) );
int IndexGetEntry( const char* path, unsigned int* mode, char hexout[41], int* stage );
void IndexSetEntry( const char* path, unsigned int mode, const char* hex, int stage );

void PrintBlobCommitInfo( const char* blob, struct commit* commit );

void GetLinks( void(*cb)( const char* ) );

struct CheckoutData
{
    const char* from;
    const char* to;
    size_t size;   /* expected size, or SIZE_MAX if unknown (legacy placeholder) */
};

int ReadCache();
void ListFiles( void(*cb)( const char*, const char*, const char* ) );
/* Returns the number of files that could not be restored. */
int CheckoutFiles( struct CheckoutData(*cb)() );

const char* GetSha1( const char* name );

#ifdef __cplusplus
}
#endif

#endif
