/* must come first: sets the feature macros (_GNU_SOURCE etc.) for all system headers */
#include "git/git-compat-util.h"

#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "git/cache.h"
#include "git/config.h"
#include "git/dir.h"
#include "git/git-compat-util.h"
#include "git/pathspec.h"
#include "git/revision.h"
#include "git/list-objects.h"
#include "git/submodule.h"
#include "git/lockfile.h"
#include "git/repository.h"
#include "git/hashmap.h"
#include "git/tree.h"
#include "git/streaming.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "glue.h"
#include "verify.h"

static char s_tmpbuf[4096];
static struct pathspec pathspec;
static int prefixlen;

const char* SetupGitDirectory()
{
    const char* prefix = setup_git_directory();
    prefixlen = prefix ? strlen( prefix ) : 0;
    return prefix;
}

const char* GetGitDir()
{
    const char* gitdir = getenv( GIT_DIR_ENVIRONMENT );
    if( gitdir ) return gitdir;
    char* cwd = xgetcwd();
    int len = strlen( cwd );
    sprintf( s_tmpbuf, "%s%s.git", cwd, len && cwd[len-1] != '/' ? "/" : "" );
    free( cwd );
    return s_tmpbuf;
}

const char* GetGitWorkTree()
{
    return get_git_work_tree();
}

void ParsePathspec( const char* prefix, const char** patterns )
{
    static int parsed = 0;
    if( parsed ) clear_pathspec( &pathspec );
    parse_pathspec( &pathspec, 0, PATHSPEC_PREFER_CWD, prefix, patterns );
    parsed = 1;
}

int CopyFdToFd( int in, int out, uint64_t* copied )
{
    *copied = 0;
#ifdef __linux__
    /* copy_file_range only works between regular files (git filters use pipes). */
    struct stat si, so;
    if( fstat( in, &si ) == 0 && fstat( out, &so ) == 0 && S_ISREG( si.st_mode ) && S_ISREG( so.st_mode ) )
    {
        for(;;)
        {
            ssize_t r = copy_file_range( in, NULL, out, NULL, 1 << 30, 0 );
            if( r > 0 ) { *copied += r; continue; }
            if( r == 0 ) return 0;
            if( errno == EINTR ) continue;
            if( *copied == 0 ) break;   /* not supported here, fall back to read/write */
            return -1;
        }
    }
#endif
    enum { BufSize = 64 * 1024 };
    char buf[BufSize];
    for(;;)
    {
        ssize_t r = read( in, buf, BufSize );
        if( r == 0 ) return 0;
        if( r < 0 )
        {
            if( errno == EINTR ) continue;
            return -1;
        }
        char* p = buf;
        while( r > 0 )
        {
            ssize_t w = write( out, p, r );
            if( w < 0 )
            {
                if( errno == EINTR ) continue;
                return -1;
            }
            p += w;
            r -= w;
            *copied += w;
        }
    }
}

int CheckIfConfigKeyExists( const char* key )
{
    const char* tmp;
    return !git_config_get_value( key, &tmp );
}

void SetConfigKey( const char* key, const char* val )
{
    git_config_set( key, val );
}

int GetConfigKey( const char* key, const char** val )
{
    return !git_config_get_value( key, val );
}

int GetConfigSetKey( const char* key, const char** val, struct config_set* cs )
{
    int ret = git_configset_get_value( cs, key, val );
    if( ret )
    {
        ret = git_config_get_value( key, val );
    }
    return !ret;
}

struct config_set* NewConfigSet()
{
    struct config_set* cs = (struct config_set*)malloc( sizeof( struct config_set ) );
    git_configset_init( cs );
    return cs;
}

void ConfigSetAddFile( struct config_set* cs, const char* file )
{
    git_configset_add_file( cs, file );
}

void FreeConfigSet( struct config_set* cs )
{
    git_configset_clear( cs );
}

struct rev_info* NewRevInfo()
{
    struct rev_info* revs = (struct rev_info*)malloc( sizeof( struct rev_info ) );
    init_revisions( revs, NULL );
    return revs;
}

void AddRevHead( struct rev_info* revs )
{
    add_head_to_pending( revs );
}

void AddRevAll( struct rev_info* revs )
{
    const char* argv[2] = { "", "--all" };
    verify( setup_revisions( 2, argv, revs, NULL ) == 1 );
}

int AddRev( struct rev_info* revs, const char* rev )
{
    struct object_id oid;
    struct object* obj;
    if( get_oid( rev, &oid ) )
    {
        return 1;
    }
    obj = parse_object( &oid );
    if( !obj )
    {
        return 1;
    }
    add_pending_object( revs, obj, rev );
    return 0;
}

void PrepareRevWalk( struct rev_info* revs )
{
    verify( prepare_revision_walk( revs ) == 0 );
}

void FreeRevs( struct rev_info* revs )
{
    free( revs );
    reset_revision_walk();
}

struct commit* GetRevision( struct rev_info* revs )
{
    return get_revision( revs );
}

static void null_show_commit( struct commit* a, void* b ) {}
static void null_show_object( struct object* a, const char* b, void* c ) {}

static void show_fat_object( struct object* obj, const char* name, void* data )
{
    if( obj->type == OBJ_BLOB )
    {
        unsigned long size;
        struct object_info oi = { NULL };
        oi.sizep = &size;
        sha1_object_info_extended( obj->oid.hash, &oi, OBJECT_INFO_LOOKUP_REPLACE );
        if( IsFatMagicLen( size ) )
        {
            enum object_type type;
            void* ptr = read_sha1_file( obj->oid.hash, &type, &size );
            if( ptr && IsFatMagicLen( size ) && memcmp( ptr, "#$# git-fat ", 12 ) == 0 )
            {
                ((void(*)(char*))data)( ptr );
            }
            free( ptr );
        }
    }
}

void GetFatObjectsFromRevs( struct rev_info* revs, int nowalk, void(*cb)( char* ) )
{
    revs->blob_objects = 1;
    revs->tree_objects = 1;
    revs->no_walk = nowalk;
    traverse_commit_list( revs, null_show_commit, show_fat_object, cb );
}

static void show_object( struct object* obj, const char* name, void* data )
{
    if( obj->type == OBJ_BLOB )
    {
        unsigned long size;
        struct object_info oi = { NULL };
        oi.sizep = &size;
        sha1_object_info_extended( obj->oid.hash, &oi, OBJECT_INFO_LOOKUP_REPLACE );
        ((void(*)(char*,size_t))data)( sha1_to_hex( obj->oid.hash ), size );
    }
}

void GetObjectsFromRevs( struct rev_info* revs, void(*cb)( char*, size_t ) )
{
    revs->blob_objects = 1;
    revs->tree_objects = 1;
    traverse_commit_list( revs, null_show_commit, show_object, cb );
}

void GetCommitList( struct rev_info* revs, void(*cb)( char* ) )
{
    struct commit* commit;
    while( ( commit = get_revision( revs ) ) != NULL )
    {
        ((void(*)(char*))cb)( sha1_to_hex( commit->object.oid.hash ) );
    }
}

struct TreeCallbacks
{
    int(*find)( const char* );
    void(*add)( const char*, struct commit* );
};

static struct commit* tree_commit;

static int ReadTree( const unsigned char* sha1, struct strbuf* base, const char* pathname, unsigned int mode, int stage, void* _cb )
{
    struct TreeCallbacks* cb = (struct TreeCallbacks*)_cb;

    if( S_ISGITLINK( mode ) )
    {
        return 0;
    }
    if( S_ISDIR( mode ) )
    {
        return READ_TREE_RECURSIVE;
    }

    int found = cb->find( sha1 );
    if( found )
    {
        cb->add( sha1, tree_commit );
    }

    return 0;
}

void GetCommitsForBlobs( struct rev_info* revs, int(*find)( const char* ), void(*add)( const char*, struct commit* ) )
{
    struct TreeCallbacks cb;
    cb.find = find;
    cb.add = add;
    while( ( tree_commit = get_revision( revs ) ) != NULL )
    {
        read_tree_recursive( tree_commit->tree, "", 0, 0, &pathspec, ReadTree, &cb );
    }
}

void PrintBlobCommitInfo( const char* blob, struct commit* commit )
{
    printf( "blob %s\n", sha1_to_hex( blob ) );
    printf( "commit %s\n", sha1_to_hex( commit->object.oid.hash ) );

    const char* msg = get_commit_buffer( commit, NULL );
    printf( "%s\n", msg );
}

int ReadCache()
{
    return read_cache();
}

void ListFiles( void(*cb)( const char*, const char*, const char* ) )
{
    const char* super_prefix = get_super_prefix();

    for( int i=0; i<active_nr; i++ )
    {
        const struct cache_entry* ce = active_cache[i];
        if( ce->ce_flags & CE_UPDATE ) continue;
        char buf[1024];
        char* ptr = buf;
        if( super_prefix )
        {
            size_t len = strlen( super_prefix );
            memcpy( ptr, super_prefix, len );
            ptr += len;
        }

        size_t len = strlen( ce->name );
        memcpy( ptr, ce->name, len );
        ptr += len;

        *ptr = '\0';

        static char* ps_matched;
        if( match_pathspec( &pathspec, buf, ptr-buf, 0, ps_matched, S_ISDIR( ce->ce_mode ) || S_ISGITLINK( ce->ce_mode ) ) )
        {
            cb( buf, buf + prefixlen, (const char*)ce->oid.hash );
        }
    }
}

static struct lock_file lock_file;

int CheckoutFiles( struct CheckoutData(*cb)() )
{
    int failed = 0;
    struct CheckoutData data = cb();
    if( !data.from ) return 0;

    assert( &the_index );
    int newfd = hold_locked_index( &lock_file, LOCK_DIE_ON_ERROR );

    do
    {
        int namelen = strlen( data.to );
        int pos = cache_name_pos( data.to, namelen );

        if( pos < 0 ) pos = -pos - 1;

        while( pos < active_nr )
        {
            struct cache_entry* ce = active_cache[pos];
            if( ce_namelen( ce ) != namelen || memcmp( ce->name, data.to, namelen ) ) break;
            pos++;

            /* Check the cached object before touching the working tree file. */
            int in = open( data.from, O_RDONLY );
            if( in < 0 )
            {
                fprintf( stderr, "Cannot open %s: %s\n", data.from, strerror( errno ) );
                failed++;
                break;
            }
            struct stat sin;
            if( fstat( in, &sin ) != 0 || !S_ISREG( sin.st_mode ) ||
                ( data.size != SIZE_MAX && (uint64_t)sin.st_size != data.size ) )
            {
                fprintf( stderr, "Not restoring %s: %s is damaged; run 'git fat verify'\n", data.to, data.from );
                close( in );
                failed++;
                break;
            }

            /* Copy into a temporary file next to the target and rename it over the placeholder
               only after it was written and closed successfully. Any failure, including a
               delayed write error reported by close(), leaves the placeholder untouched. */
            struct stat sout;
            if( lstat( data.to, &sout ) != 0 )
            {
                fprintf( stderr, "Cannot stat %s: %s\n", data.to, strerror( errno ) );
                close( in );
                failed++;
                break;
            }
            struct strbuf tmp = STRBUF_INIT;
            const char* slash = strrchr( data.to, '/' );
            if( slash ) strbuf_add( &tmp, data.to, slash - data.to + 1 );
            strbuf_addstr( &tmp, ".git-lard-XXXXXX" );
            int out = mkstemp( tmp.buf );
            if( out < 0 )
            {
                fprintf( stderr, "Cannot create temporary file for %s: %s\n", data.to, strerror( errno ) );
                strbuf_release( &tmp );
                close( in );
                failed++;
                break;
            }
            uint64_t copied;
            int err = CopyFdToFd( in, out, &copied );
            int saved = errno;
            close( in );
            if( err == 0 && data.size != SIZE_MAX && copied != data.size ) { err = -1; saved = EIO; }
            if( err == 0 && fchmod( out, sout.st_mode & 07777 ) != 0 ) { err = -1; saved = errno; }
            if( close( out ) != 0 && err == 0 ) { err = -1; saved = errno; }
            if( err == 0 && rename( tmp.buf, data.to ) != 0 ) { err = -1; saved = errno; }
            if( err != 0 )
            {
                unlink( tmp.buf );
                fprintf( stderr, "Error restoring %s: %s\n", data.to, strerror( saved ) );
                strbuf_release( &tmp );
                failed++;
                break;
            }
            strbuf_release( &tmp );

            struct stat st;
            lstat( ce->name, &st );
            fill_stat_cache_info( ce, &st );
            ce->ce_flags |= CE_UPDATE_IN_BASE;

            break;
        }
        data = cb();
    }
    while( data.from );

    the_index.cache_changed |= CE_ENTRY_CHANGED;

    if( 0 <= newfd && write_locked_index( &the_index, &lock_file, COMMIT_LOCK ) )
    {
        fprintf( stderr, "Unable to write new index file\n" );
        exit( 1 );
    }
    return failed;
}

const char* GetSha1( const char* name )
{
    unsigned char sha1[20];
    if( !get_sha1( name, sha1 ) )
    {
        return sha1_to_hex( sha1 );
    }
    else
    {
        return NULL;
    }
}

void GetLinks( void (*cb)( const char* ) )
{
    struct strbuf fullname = STRBUF_INIT;
    struct repository *repo = the_repository;
    repo_read_gitmodules( repo );
    if( repo != NULL )
    {
        repo_read_index( repo );
        for( int i = 0; i < repo->index->cache_nr; i++ )
        {
            const struct cache_entry *ce = repo->index->cache[i];

            strbuf_reset( &fullname );
            if( repo->submodule_prefix )
            {
                strbuf_addstr( &fullname, repo->submodule_prefix );
            }
            strbuf_addstr( &fullname, ce->name );

            if( S_ISGITLINK( ce->ce_mode ) )
            {
                cb( fullname.buf );
            }
        }
    }
}

/* ---- blob paths across history (git fat find) ---- */

struct SeenEntry
{
    struct hashmap_entry ent;
    char key[FLEX_ARRAY];
};

static int SeenCmp( const void* unused, const void* a, const void* b, const void* keydata )
{
    const struct SeenEntry* e1 = a;
    const struct SeenEntry* e2 = b;
    return strcmp( e1->key, keydata ? (const char*)keydata : e2->key );
}

static struct hashmap s_seen;
static void(*s_pathcb)( const char*, const char* );

static int BlobPathTree( const unsigned char* sha1, struct strbuf* base, const char* pathname, unsigned int mode, int stage, void* ctx )
{
    if( S_ISGITLINK( mode ) ) return 0;
    struct strbuf key = STRBUF_INIT;
    strbuf_addstr( &key, sha1_to_hex( sha1 ) );
    strbuf_addch( &key, ' ' );
    strbuf_addbuf( &key, base );
    strbuf_addstr( &key, pathname );

    unsigned int h = strhash( key.buf );
    struct SeenEntry probe;
    hashmap_entry_init( &probe, h );
    int seen = hashmap_get( &s_seen, &probe, key.buf ) != NULL;
    if( !seen )
    {
        struct SeenEntry* e;
        FLEX_ALLOC_STR( e, key, key.buf );
        hashmap_entry_init( e, h );
        hashmap_add( &s_seen, e );
        if( !S_ISDIR( mode ) )
        {
            s_pathcb( key.buf + 41, sha1_to_hex( sha1 ) );
        }
    }
    strbuf_release( &key );
    if( S_ISDIR( mode ) ) return seen ? 0 : READ_TREE_RECURSIVE;
    return 0;
}

void GetBlobPathsFromRevs( struct rev_info* revs, void(*cb)( const char*, const char* ) )
{
    struct pathspec all;
    memset( &all, 0, sizeof( all ) );
    hashmap_init( &s_seen, SeenCmp, NULL, 0 );
    s_pathcb = cb;
    struct commit* commit;
    while( ( commit = get_revision( revs ) ) != NULL )
    {
        read_tree_recursive( commit->tree, "", 0, 0, &all, BlobPathTree, NULL );
    }
    hashmap_free( &s_seen, 1 );
}

/* ---- object database / index helpers (git fat index-filter) ---- */

void* ReadBlobHex( const char* hex, size_t* size )
{
    unsigned char sha1[20];
    if( get_sha1_hex( hex, sha1 ) ) return NULL;
    enum object_type type;
    unsigned long sz;
    void* ptr = read_sha1_file( sha1, &type, &sz );
    if( !ptr || type != OBJ_BLOB )
    {
        free( ptr );
        return NULL;
    }
    *size = sz;
    return ptr;
}

int WriteBlob( const void* buf, size_t size, char hexout[41] )
{
    unsigned char sha1[20];
    if( write_sha1_file( buf, size, "blob", sha1 ) ) return -1;
    memcpy( hexout, sha1_to_hex( sha1 ), 41 );
    return 0;
}

static struct lock_file index_lock;

void IndexLock()
{
    hold_locked_index( &index_lock, LOCK_DIE_ON_ERROR );
    if( read_cache() < 0 )
    {
        fprintf( stderr, "index file corrupt\n" );
        exit( 1 );
    }
}

void IndexWrite()
{
    if( write_locked_index( &the_index, &index_lock, COMMIT_LOCK ) )
    {
        fprintf( stderr, "Unable to write new index file\n" );
        exit( 1 );
    }
}

void IndexSetEntry( const char* path, unsigned int mode, const char* hex, int stage )
{
    unsigned char sha1[20];
    if( get_sha1_hex( hex, sha1 ) )
    {
        fprintf( stderr, "invalid sha1 %s\n", hex );
        exit( 1 );
    }
    struct cache_entry* ce = make_cache_entry( mode, sha1, path, stage, 0 );
    if( !ce || add_cache_entry( ce, ADD_CACHE_OK_TO_ADD | ADD_CACHE_OK_TO_REPLACE ) )
    {
        fprintf( stderr, "Unable to update index entry %s\n", path );
        exit( 1 );
    }
}

void IndexReplaceBlobs( const char*(*cb)( const char*, unsigned int, const char* ) )
{
    struct Change { char* name; unsigned int mode; int stage; char hex[41]; };
    struct Change* changes = NULL;
    int nr = 0, alloc = 0;
    for( int i=0; i<active_nr; i++ )
    {
        const struct cache_entry* ce = active_cache[i];
        const char* newhex = cb( ce->name, ce->ce_mode, oid_to_hex( &ce->oid ) );
        if( !newhex ) continue;
        ALLOC_GROW( changes, nr + 1, alloc );
        changes[nr].name = xstrdup( ce->name );
        changes[nr].mode = ce->ce_mode;
        changes[nr].stage = ce_stage( ce );
        memcpy( changes[nr].hex, newhex, 41 );
        nr++;
    }
    for( int i=0; i<nr; i++ )
    {
        IndexSetEntry( changes[i].name, changes[i].mode, changes[i].hex, changes[i].stage );
        free( changes[i].name );
    }
    free( changes );
}

int IndexGetEntry( const char* path, unsigned int* mode, char hexout[41], int* stage )
{
    int len = strlen( path );
    int pos = cache_name_pos( path, len );
    if( pos < 0 ) pos = -pos - 1;
    if( pos >= active_nr ) return 0;
    const struct cache_entry* ce = active_cache[pos];
    if( ce_namelen( ce ) != len || memcmp( ce->name, path, len ) ) return 0;
    *mode = ce->ce_mode;
    *stage = ce_stage( ce );
    memcpy( hexout, oid_to_hex( &ce->oid ), 41 );
    return 1;
}

struct git_istream* OpenBlobStream( const char* hex, size_t* size )
{
    unsigned char sha1[20];
    if( get_sha1_hex( hex, sha1 ) ) return NULL;
    enum object_type type;
    unsigned long sz;
    struct git_istream* st = open_istream( sha1, &type, &sz, NULL );
    if( !st ) return NULL;
    if( type != OBJ_BLOB )
    {
        close_istream( st );
        return NULL;
    }
    *size = sz;
    return st;
}

ssize_t ReadBlobStream( struct git_istream* st, char* buf, size_t len )
{
    return read_istream( st, buf, len );
}

void CloseBlobStream( struct git_istream* st )
{
    close_istream( st );
}
