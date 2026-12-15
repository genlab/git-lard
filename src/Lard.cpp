#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>
#include <map>
#include <set>
#include <stdint.h>
#include <sstream>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <utime.h>
#include <vector>
#include <openssl/ssl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "Buffer.hpp"
#include "Debug.hpp"
#include "FileMap.hpp"
#include "Filesystem.hpp"
#include "glue.h"
#include "Lard.hpp"

static set_str* ptr_set_str;
static map_strsize* ptr_map_strsize;

static int checkarg( int argc, char** argv, const char* arg )
{
    for( int i=0; i<argc; i++ )
    {
        if( strcmp( argv[i], arg ) == 0 ) return i;
    }
    return -1;
}

Lard::Lard( const char* commandName )
    : m_commandName( commandName )
{
    auto prefix = SetupGitDirectory();
    if( prefix ) m_prefix = prefix;
    m_gitdir = GetGitDir();
    m_objdir = m_gitdir + "/fat/objects";

    DBGPRINT( "Prefix: " << m_prefix );
    DBGPRINT( "Git dir: " << m_gitdir );
    DBGPRINT( "Obj dir: " << m_objdir );
}

Lard::~Lard()
{
}

void Lard::Init( int argc, char** argv )
{
    Setup();
    if( IsInitDone() )
    {
        printf( "Git lard already configured for %s, check configuration in .git/config\n", GetGitWorkTree() );
        printf( "    Note: migration from git-fat may require changing executable name.\n" );
    }
    else
    {
        SetConfigKey( "filter.fat.clean", "git-fat filter-clean" );
        SetConfigKey( "filter.fat.smudge", "git-fat filter-smudge" );
    }

    if( checkarg( argc, argv, "-r" ) != -1 )
    {
        SubmoduleInit( true );
    }
}

static std::vector<const char*> RelativeComplement( const set_str& s1, const set_str& s2 )
{
    std::vector<const char*> ret;
    for( auto& v : s1 )
    {
        if( s2.find( v ) == s2.end() )
        {
            ret.emplace_back( v );
        }
    }
    return ret;
}

static std::vector<const char*> Intersect( const set_str& s1, const set_str& s2 )
{
    std::vector<const char*> ret;
    for( auto& v : s1 )
    {
        if( s2.find( v ) != s2.end() )
        {
            ret.emplace_back( v );
        }
    }
    return ret;
}

void Lard::Status( int argc, char** argv )
{
    Setup();
    const auto catalog = ListDirectory( m_objdir );
    DBGPRINT( "Fat objects: " << catalog.size() );
    bool all = checkarg( argc, argv, "--all" ) != -1;
    const auto referenced = ReferencedObjects( all, false, nullptr );
    DBGPRINT( "Referenced objects: " << referenced.size() );

    const auto garbage = RelativeComplement( catalog, referenced );
    const auto orphans = RelativeComplement( referenced, catalog );

    if( all )
    {
        for( auto& v : referenced )
        {
            printf( "%s\n", v );
        }
    }
    if( !orphans.empty() )
    {
        printf( "Orphan objects:\n" );
        for( auto& v : orphans )
        {
            printf( "    %s\n", v );
        }
    }
    if( !garbage.empty() )
    {
        printf( "Garbage objects:\n" );
        for( auto& v : garbage )
        {
            printf( "    %s\n", v );
        }
    }
}

void Lard::GC()
{
    const auto catalog = ListDirectory( m_objdir );
    const auto referenced = ReferencedObjects( false, false, nullptr );
    const auto garbage = RelativeComplement( catalog, referenced );
    printf( "Unreferenced objects to remove: %zu\n", garbage.size() );
    for( auto& v : garbage )
    {
        auto fn = GetObjectFn( v );
        printf( "%10" PRIu64 " %s\n", GetFileSize( fn ), v );
        unlink( fn );
    }
}

void Lard::Verify()
{
    std::vector<std::pair<const char*, const char*>> corrupted;
    const auto catalog = ListDirectory( m_objdir );
    for( auto& v : catalog )
    {
        auto fn = GetObjectFn( v );
        FileMap<char> f( fn );
        auto sha1 = CalcSha1( f, f.DataSize() );
        if( strncmp( v, sha1, 40 ) != 0 )
        {
            corrupted.emplace_back( v, Buffer::Store( sha1, 40 ) );
        }
    }
    if( !corrupted.empty() )
    {
        printf( "Corrupted objects: %zu\n", corrupted.size() );
        for( auto& v : corrupted )
        {
            printf( "%s data hash is %s\n", v.first, v.second );
        }
        exit( 1 );
    }
}

static map_strsize* ptr_find_blobs;
static std::map<std::string, std::set<size_t>>* ptr_find_paths;

// Lists paths that held blobs larger than the threshold anywhere in history, in the same format
// as git-fat, ready to be pasted into .gitattributes or fed to index-filter.
void Lard::Find( int argc, char** argv )
{
    if( argc < 1 )
    {
        fprintf( stderr, "Usage: git fat find <size in bytes>\n" );
        exit( 1 );
    }
    const auto threshold = strtoull( argv[0], nullptr, 10 );
    auto blobsizes = GenLargeBlobs( threshold );
    const auto time0 = std::chrono::high_resolution_clock::now();

    std::map<std::string, std::set<size_t>> pathsizes;
    ptr_find_blobs = &blobsizes;
    ptr_find_paths = &pathsizes;

    auto cb = []( const char* path, const char* sha1 ) {
        auto it = ptr_find_blobs->find( sha1 );
        if( it != ptr_find_blobs->end() )
        {
            (*ptr_find_paths)[path].insert( it->second );
        }
    };

    rev_info* revs = NewRevInfo();
    AddRevAll( revs );
    PrepareRevWalk( revs );
    GetBlobPathsFromRevs( revs, cb );
    FreeRevs( revs );

    const auto time1 = std::chrono::high_resolution_clock::now();
    DBGPRINT( "Found " << pathsizes.size() << " paths [elapsed: " << std::chrono::duration_cast<std::chrono::milliseconds>( time1 - time0 ).count() << "ms]" );

    std::vector<std::pair<const std::string*, const std::set<size_t>*>> sorted;
    size_t maxlen = 0;
    for( auto& v : pathsizes )
    {
        sorted.emplace_back( &v.first, &v.second );
        maxlen = std::max( maxlen, v.first.size() );
    }
    std::stable_sort( sorted.begin(), sorted.end(), []( const auto& a, const auto& b ) { return *a.second->rbegin() > *b.second->rbegin(); } );
    for( auto& v : sorted )
    {
        printf( "%-*s filter=fat -text # %10zu %zu\n", (int)maxlen, v.first->c_str(), *v.second->rbegin(), v.second->size() );
    }
}

// .gitattributes files are never converted, so attribute rules stay readable by git.
static bool IsAttributesFile( const std::string& path )
{
    static const std::string name = ".gitattributes";
    return path == name || ( path.size() > name.size() && path.compare( path.size() - name.size() - 1, std::string::npos, "/" + name ) == 0 );
}

// Turns a path into a .gitattributes pattern that matches exactly that path and nothing else.
// Glob characters and a leading # or ! are escaped with a backslash. Paths containing whitespace,
// control characters or double quotes are written C-style quoted ("..."), which git supports in
// .gitattributes (including the git version git-lard is built against), so whitespace is matched
// literally. Plain paths are left unchanged.
static std::string AttributePattern( const std::string& path )
{
    std::string pat;
    bool quote = false;
    for( size_t i=0; i<path.size(); i++ )
    {
        const unsigned char c = path[i];
        if( c == '*' || c == '?' || c == '[' || c == '\\' ) pat += '\\';
        else if( i == 0 && ( c == '#' || c == '!' ) ) pat += '\\';
        if( c <= ' ' || c == '"' || c == 0x7f ) quote = true;
        pat += (char)c;
    }
    if( !quote ) return pat;

    std::string ret = "\"";
    for( const unsigned char c : pat )
    {
        switch( c )
        {
        case '"': ret += "\\\""; break;
        case '\\': ret += "\\\\"; break;
        case '\t': ret += "\\t"; break;
        case '\n': ret += "\\n"; break;
        default:
            if( c < ' ' || c == 0x7f )
            {
                char oct[5];
                snprintf( oct, sizeof( oct ), "\\%03o", c );
                ret += oct;
            }
            else
            {
                ret += (char)c;
            }
        }
    }
    ret += '"';
    return ret;
}

static std::set<std::string>* ptr_filter_files;
static Lard* ptr_lard;
static std::string* ptr_index_filter_dir;

// For use with: git filter-branch --index-filter 'git fat index-filter <filelist> [--manage-gitattributes]'
// Replaces the listed files in the index with git-fat placeholders, caching results per blob.
void Lard::IndexFilter( int argc, char** argv )
{
    if( argc < 1 )
    {
        fprintf( stderr, "Usage: git fat index-filter <filelist> [--manage-gitattributes]\n" );
        exit( 1 );
    }
    Setup();
    const bool manageAttributes = checkarg( argc, argv, "--manage-gitattributes" ) != -1;

    FILE* lf = fopen( argv[0], "rb" );
    if( !lf )
    {
        fprintf( stderr, "Cannot open %s\n", argv[0] );
        exit( 1 );
    }
    std::set<std::string> files;
    std::vector<std::string> fileOrder;
    char line[4096];
    while( fgets( line, sizeof( line ), lf ) )
    {
        std::string l( line );
        const auto b = l.find_first_not_of( " \t\r\n" );
        if( b == std::string::npos ) continue;
        const auto e = l.find_last_not_of( " \t\r\n" );
        l = l.substr( b, e - b + 1 );
        if( files.insert( l ).second ) fileOrder.emplace_back( l );
    }
    fclose( lf );

    std::string cacheDir = m_gitdir + "/fat/index-filter";
    CreateDirStruct( cacheDir );

    ptr_filter_files = &files;
    ptr_lard = this;
    ptr_index_filter_dir = &cacheDir;

    IndexLock();

    auto cb = []( const char* name, unsigned int mode, const char* hex ) -> const char* {
        if( ptr_filter_files->find( name ) == ptr_filter_files->end() ) return nullptr;
        if( S_ISLNK( mode ) ) return nullptr;
        if( IsAttributesFile( name ) ) return nullptr;

        static char cleaned[41];
        const std::string hashfile = *ptr_index_filter_dir + "/" + hex;
        if( FILE* f = fopen( hashfile.c_str(), "rb" ) )
        {
            const bool ok = fread( cleaned, 1, 40, f ) == 40;
            fclose( f );
            if( ok )
            {
                cleaned[40] = '\0';
                return cleaned;
            }
        }

        // Stream the blob so that large historical files are never held in memory.
        size_t size;
        git_istream* st = OpenBlobStream( hex, &size );
        if( !st )
        {
            fprintf( stderr, "Cannot read blob %s (%s)\n", hex, name );
            exit( 1 );
        }
        char* outbuf = nullptr;
        size_t outsize = 0;
        FILE* out = open_memstream( &outbuf, &outsize );
        auto reader = [st]( char* buf, size_t len ) -> ssize_t { return ReadBlobStream( st, buf, len ); };
        if( !out || !ptr_lard->FilterClean( reader, out ) )
        {
            fprintf( stderr, "Cannot clean %s\n", name );
            exit( 1 );
        }
        CloseBlobStream( st );
        fclose( out );

        if( WriteBlob( outbuf, outsize, cleaned ) != 0 )
        {
            fprintf( stderr, "Cannot write blob for %s\n", name );
            exit( 1 );
        }
        free( outbuf );

        if( FILE* f = fopen( hashfile.c_str(), "wb" ) )
        {
            fprintf( f, "%s\n", cleaned );
            fclose( f );
        }
        return cleaned;
    };

    IndexReplaceBlobs( cb );

    if( manageAttributes )
    {
        unsigned int mode = 0100644;
        int stage = 0;
        char hex[41];
        std::string content;
        if( IndexGetEntry( ".gitattributes", &mode, hex, &stage ) )
        {
            size_t size;
            char* data = (char*)ReadBlobHex( hex, &size );
            if( data )
            {
                content.assign( data, size );
                free( data );
            }
            // git-fat rewrites the file line by line (splitlines + "\n".join)
            if( !content.empty() && content.back() == '\n' ) content.pop_back();
            if( !content.empty() ) content += '\n';
        }
        for( auto& f : fileOrder )
        {
            if( IsAttributesFile( f ) ) continue;
            content += AttributePattern( f ) + " filter=fat -text\n";
        }
        char newhex[41];
        if( WriteBlob( content.data(), content.size(), newhex ) != 0 )
        {
            fprintf( stderr, "Cannot write .gitattributes blob\n" );
            exit( 1 );
        }
        IndexSetEntry( ".gitattributes", mode, newhex, stage );
    }

    IndexWrite();
}

// file content -> fat-sha-magic
void Lard::Clean()
{
    Setup();
    auto reader = []( char* buf, size_t len ) -> ssize_t {
        const size_t r = fread( buf, 1, len, stdin );
        return ( r == 0 && ferror( stdin ) ) ? -1 : (ssize_t)r;
    };
    if( !FilterClean( reader, stdout ) ) exit( 1 );
}

// Streams the input into a temporary file in the object store while hashing it, then moves it
// into place atomically. Memory use is constant regardless of file size.
// Fills buf completely unless the input ends. Returns bytes read (less than len only at the end of
// input), or -1 on error.
static ssize_t ReadFull( const Lard::ReadFn& read, char* buf, size_t len )
{
    size_t total = 0;
    while( total < len )
    {
        const ssize_t r = read( buf + total, len - total );
        if( r < 0 ) return -1;
        if( r == 0 ) break;
        total += r;
    }
    return total;
}

bool Lard::FilterClean( const ReadFn& read, FILE* out )
{
    enum { ChunkSize = 1024 * 1024 };
    std::vector<char> buf( ChunkSize );

    ssize_t rd = ReadFull( read, buf.data(), ChunkSize );
    if( rd < 0 )
    {
        fprintf( stderr, "git-lard filter-clean: error reading input\n" );
        return false;
    }
    size_t len = rd;

    // Working tree file is an unsmudged placeholder: pass it through unchanged.
    if( IsFatMagicLen( len ) )
    {
        const char* sha1;
        size_t size;
        if( Decode( buf.data(), len, sha1, size ) )
        {
            return fwrite( buf.data(), 1, len, out ) == len && fflush( out ) == 0;
        }
    }

    std::string tmpl = m_objdir + "/tmpXXXXXX";
    std::vector<char> tmpname( tmpl.begin(), tmpl.end() );
    tmpname.push_back( '\0' );
    int fd = mkstemp( tmpname.data() );
    if( fd < 0 )
    {
        fprintf( stderr, "git-lard filter-clean: cannot create temporary file in %s: %s\n", m_objdir.c_str(), strerror( errno ) );
        return false;
    }

    SHA_CTX ctx;
    SHA1_Init( &ctx );
    size_t size = 0;
    bool ok = true;
    for(;;)
    {
        if( len > 0 )
        {
            SHA1_Update( &ctx, buf.data(), len );
            size += len;
            const char* p = buf.data();
            size_t left = len;
            while( left > 0 )
            {
                ssize_t w = write( fd, p, left );
                if( w < 0 )
                {
                    if( errno == EINTR ) continue;
                    ok = false;
                    break;
                }
                p += w;
                left -= w;
            }
            if( !ok ) break;
        }
        if( len < ChunkSize ) break;
        rd = ReadFull( read, buf.data(), ChunkSize );
        if( rd < 0 )
        {
            fprintf( stderr, "git-lard filter-clean: error reading input\n" );
            ok = false;
            break;
        }
        len = rd;
    }
    if( close( fd ) != 0 ) ok = false;
    if( !ok )
    {
        fprintf( stderr, "git-lard filter-clean: error writing %s: %s\n", tmpname.data(), strerror( errno ) );
        unlink( tmpname.data() );
        return false;
    }

    unsigned char sha1[20];
    SHA1_Final( sha1, &ctx );
    const char* hex = Sha1ToHex( sha1 );
    auto path = GetObjectFn( hex );

    if( Exists( path ) )
    {
        DBGPRINT( "git-lard filter-clean: cache already exists " << path );
        unlink( tmpname.data() );
    }
    else
    {
        const mode_t mask = umask( 0 );
        umask( mask );
        chmod( tmpname.data(), 0444 & ~mask );
        if( rename( tmpname.data(), path ) != 0 )
        {
            fprintf( stderr, "git-lard filter-clean: cannot move object to %s: %s\n", path, strerror( errno ) );
            unlink( tmpname.data() );
            return false;
        }
        DBGPRINT( "git-lard filter-clean: caching to " << path );
    }

    size_t enclen;
    const char* encoded = Encode( hex, size, enclen );
    return fwrite( encoded, 1, enclen, out ) == enclen && fflush( out ) == 0;
}

// fat-sha-magic -> file content
// Git feeds filters through pipes, so stdin cannot be seeked; read it sequentially.
void Lard::Smudge()
{
    enum { ChunkSize = 64 * 1024 };

    Setup();

    char buf[ChunkSize];
    size_t len = fread( buf, 1, ChunkSize, stdin );

    const char* sha1;
    size_t size;
    if( IsFatMagicLen( len ) && feof( stdin ) && Decode( buf, len, sha1, size ) )
    {
        auto fn = GetObjectFn( sha1 );
        int srcfd = open( fn, O_RDONLY );
        if( srcfd >= 0 )
        {
            fflush( stdout );
            uint64_t copied;
            int err = CopyFdToFd( srcfd, fileno( stdout ), &copied );
            close( srcfd );
            if( err != 0 )
            {
                fprintf( stderr, "git-lard filter-smudge: error restoring from %s: %s\n", fn, strerror( errno ) );
                exit( 1 );
            }
            if( size != SIZE_MAX && copied != size )
            {
                fprintf( stderr, "git-lard filter-smudge: %s is damaged (expected %zu bytes, got %" PRIu64 "); run 'git fat verify'\n", fn, size, copied );
                exit( 1 );
            }
            else
            {
                DBGPRINT( "git-lard filter-smudge: restoring from " << fn );
            }
        }
        else
        {
            DBGPRINT( "git-lard filter-smudge: fat object missing " << fn );
            fwrite( buf, 1, len, stdout );
        }
    }
    else
    {
        fwrite( buf, 1, len, stdout );
        while( len == ChunkSize )
        {
            len = fread( buf, 1, ChunkSize, stdin );
            fwrite( buf, 1, len, stdout );
        }
        DBGPRINT( "git-lard filter-smudge: not a managed file" );
    }
    if( fflush( stdout ) != 0 ) exit( 1 );
}

bool Lard::Checkout()
{
    static char objbuf[1024];
    memcpy( objbuf, m_objdir.c_str(), m_objdir.size() );
    static char* objbufptr = objbuf + m_objdir.size();
    *objbufptr++ = '/';
    objbufptr[40] = '\0';
    static int objbufskip = objbufptr - objbuf;

    AssertInitDone();
    ParsePathspec( m_prefix.c_str(), nullptr );
    if( ReadCache() < 0 )
    {
        fprintf( stderr, "index file corrupt\n" );
        exit( 1 );
    }

    struct FileEntry { const char* obj; const char* fn; size_t size; };
    static std::vector<FileEntry> fileList;
    static shaset missingBlobs;
    static shamap blobToCommit;

    auto cb = []( const char* fn, const char* localFn, const char* fileSha ) {
        size_t size;
        const char* sha1 = GetFatObjectSha1( fn, &size );
        if( !sha1 ) return;
        memcpy( objbufptr, sha1, 40 );

        struct stat sb;
        if( stat( objbuf, &sb ) == 0 )
        {
            fileList.push_back( FileEntry { strdup( objbuf ), strdup( fn ), size } );
            utime( fn, nullptr );
        }
        else
        {
            char* blob = new char[20];
            memcpy( blob, fileSha, 20 );
            missingBlobs.emplace( blob );
            printf( "Data unavailable: %s %s\n", sha1, localFn );
        }
    };

    ListFiles( cb );

    static auto it = fileList.begin();
    auto listCb = []() -> struct CheckoutData {
        if( it == fileList.end() )
        {
            return CheckoutData {};
        }
        printf( "Restoring %s -> %s\n", it->obj + objbufskip, it->fn );
        CheckoutData ret { it->obj, it->fn, it->size };
        ++it;
        return ret;
    };

    const int failed = CheckoutFiles( listCb );
    printf( "\n" );
    if( failed )
    {
        fprintf( stderr, "Failed to restore %d file(s)\n", failed );
    }

    if( !missingBlobs.empty() )
    {
        printf( "!! Missing files !!\n" );

        auto find = []( const char* blob ) -> int {
            auto it = missingBlobs.find( blob );
            return it == missingBlobs.end() ? 0 : 1;
        };
        auto add = []( const char* blob, struct commit* commit )
        {
            blobToCommit[blob] = commit;
        };

        rev_info* revs = NewRevInfo();
        AddRevHead( revs );
        PrepareRevWalk( revs );
        GetCommitsForBlobs( revs, find, add );

        for( auto& v : blobToCommit )
        {
            PrintBlobCommitInfo( v.first, v.second );
        }

        FreeRevs( revs );
    }

    // deliberately leak fileList here
    return failed == 0;
}

void Lard::Pull( int argc, char** argv )
{
    Setup();

    bool all = false;
    bool nowalk = true;
    bool recurseSubmodules = false;
    bool rsyncCwd = true;
    const char* rev = nullptr;

    int n;
    for( n=0; n<argc; n++ )
    {
        if( *argv[n] == '-' )
        {
            if( strcmp( argv[n]+1, "-" ) == 0 )
            {
                n++;
                break;
            }
            if( strcmp( argv[n]+1, "-all" ) == 0 )
            {
                all = true;
                nowalk = false;
                rsyncCwd = false;
            }
            else if( strcmp( argv[n]+1, "-history" ) == 0 )
            {
                nowalk = false;
                rsyncCwd = false;
            }
            else if( strcmp( argv[n]+1, "-recurse-submodules" ) == 0 )
            {
                recurseSubmodules = true;
            }
            else if( strcmp( argv[n]+1, "-no-rsync-cwd" ) == 0 )
            {
                rsyncCwd = false;
            }
        }
        else
        {
            auto _rev = GetSha1( argv[n] );
            if( _rev )
            {
                rev = _rev;
                rsyncCwd = false;
            }
        }
    }

    DBGPRINT( "Rev: " << ( rev ? rev : "(none)" ) << ", all: " << all );

    // Paths after "--" restrict which placeholders are pulled (ignored with --all, like git-fat).
    std::vector<const char*> patterns;
    for( ; n<argc; n++ ) patterns.emplace_back( argv[n] );
    patterns.emplace_back( nullptr );
    const char** pspec = patterns.size() > 1 ? patterns.data() : nullptr;

    const auto catalog = ListDirectory( m_objdir );
    auto referenced = rsyncCwd ? ReferencedObjectsCwd( pspec )
                               : ReferencedObjects( all, nowalk, rev );
    if( !rsyncCwd && !all && pspec )
    {
        const auto matched = ReferencedObjectsCwd( pspec );
        set_str filtered;
        for( auto& v : Intersect( referenced, matched ) ) filtered.emplace( v );
        referenced = std::move( filtered );
    }
    const auto orphans = RelativeComplement( referenced, catalog );

    const auto cmd = GetRsyncCommand( false );
    bool ret = ExecuteRsync( cmd, orphans );

    const bool checkedOut = Checkout();

    if( recurseSubmodules )
    {
        SubmoduleUpdate( true );
    }

    if( !ret || !checkedOut )
    {
        exit( 1 );
    }
}

void Lard::Push( int argc, char** argv )
{
    Setup();
    bool all = checkarg( argc, argv, "--all" ) != -1;
    const auto catalog = ListDirectory( m_objdir );
    const auto referenced = ReferencedObjects( all, false, nullptr );
    const auto files = Intersect( catalog, referenced );

    const auto cmd = GetRsyncCommand( true );
    if( !ExecuteRsync( cmd, files ) )
    {
        exit( 1 );
    }
}

void Lard::Setup()
{
    CreateDirStruct( m_objdir );
}

bool Lard::IsInitDone()
{
    return CheckIfConfigKeyExists( "filter.fat.clean" ) && CheckIfConfigKeyExists( "filter.fat.smudge" );
}

void Lard::AssertInitDone()
{
    if( !IsInitDone() )
    {
        fprintf( stderr, "fatal: git-lard is not yet configured in %s repository.\nRun \"git lard init\" to configure.\n", GetGitWorkTree() );
        exit( 1 );
    }
}

const char* Lard::CalcSha1( const char* ptr, size_t size ) const
{
    unsigned char sha1[20];
    SHA1( (const unsigned char*)ptr, size, sha1 );
    return Sha1ToHex( sha1 );
}

const char* Lard::Sha1ToHex( const unsigned char sha1[20] ) const
{
    static char ret[41] = {};
    for( int i=0; i<20; i++ )
    {
        sprintf( ret+i*2, "%02x", sha1[i] );
    }
    return ret;
}

static bool IsHex40( const char* p )
{
    for( int i=0; i<40; i++ )
    {
        const char c = p[i];
        if( !( ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ) ) ) return false;
    }
    return true;
}

bool Lard::Decode( const char* data, size_t len, const char*& sha1, size_t& size )
{
    enum { MagicLen = 12 };
    static const char magic[MagicLen+1] = "#$# git-fat ";
    static char retbuf[41] = {};

    if( !IsFatMagicLen( len ) || memcmp( data, magic, MagicLen ) != 0 || !IsHex40( data + MagicLen ) ) return false;

    if( len == GitFatMagic )
    {
        // "#$# git-fat <40 hex> <%20d>\n"
        if( data[MagicLen+40] != ' ' || data[GitFatMagic-1] != '\n' ) return false;
        // right-aligned decimal: optional leading spaces, then at least one digit, nothing else
        const char* f = data + MagicLen + 41;
        int i = 0;
        while( i < 20 && f[i] == ' ' ) i++;
        if( i == 20 ) return false;
        uint64_t v = 0;
        for( ; i<20; i++ )
        {
            if( f[i] < '0' || f[i] > '9' ) return false;
            const unsigned d = f[i] - '0';
            if( v > ( UINT64_MAX - d ) / 10 ) return false;
            v = v * 10 + d;
        }
        if( v >= SIZE_MAX ) return false;   // SIZE_MAX is reserved for "size unknown"
        size = v;
    }
    else
    {
        // legacy "#$# git-fat <40 hex>\n"
        if( data[GitFatMagicV1-1] != '\n' ) return false;
        size = SIZE_MAX;
    }

    memcpy( retbuf, data + MagicLen, 40 );
    sha1 = retbuf;
    DBGPRINT( "Decoded git-fat string: hash " << sha1 << ", size: " << size );
    return true;
}

// GIT_FAT_VERSION=1 selects the legacy format, same as git-fat.
const char* Lard::Encode( const char* sha1, size_t size, size_t& len )
{
    static char ret[GitFatMagic+1];
    const char* ver = getenv( "GIT_FAT_VERSION" );
    if( ver && strcmp( ver, "1" ) == 0 )
    {
        sprintf( ret, "#$# git-fat %s\n", sha1 );
        len = GitFatMagicV1;
    }
    else
    {
        sprintf( ret, "#$# git-fat %s %20zu\n", sha1, size );
        len = GitFatMagic;
    }
    return ret;
}

const char* Lard::GetFatObjectSha1( const char* fn, size_t* outSize )
{
    struct stat sb;
    if( lstat( fn, &sb ) != 0 ) return nullptr;
    if( !S_ISREG( sb.st_mode ) || !IsFatMagicLen( sb.st_size ) ) return nullptr;

    char buf[GitFatMagic];
    FILE* f = fopen( fn, "rb" );
    if( !f ) return nullptr;
    const size_t len = fread( buf, 1, sb.st_size, f );
    fclose( f );
    if( len != (size_t)sb.st_size ) return nullptr;

    size_t size;
    const char* sha1;
    if( !Decode( buf, len, sha1, size ) )
        return nullptr;

    if( outSize ) *outSize = size;
    return sha1;
}

const char* Lard::GetObjectFn( const char* sha1 ) const
{
    static char fn[1024];
    sprintf( fn, "%s/%s", m_objdir.c_str(), sha1 );
    return fn;
}

std::vector<const char*> Lard::GetRsyncCommand( bool push ) const
{
    std::vector<const char*> ret = { "-v", "--progress", "--ignore-existing", "--from0", "--files-from=-" };

    std::string cfgPath = std::string( GetGitWorkTree() ) + "/.gitfat";

    const char *remote, *sshuser = nullptr, *sshport = nullptr, *options = nullptr;
    auto cs = NewConfigSet();
    ConfigSetAddFile( cs, cfgPath.c_str() );
    if( !GetConfigSetKey( "rsync.remote", &remote, cs ) )
    {
        fprintf( stderr, "No rsync.remote in %s", cfgPath.c_str() );
        exit( 1 );
    }
    GetConfigSetKey( "rsync.sshport", &sshport, cs );
    GetConfigSetKey( "rsync.sshuser", &sshuser, cs );
    GetConfigSetKey( "rsync.options", &options, cs );

    if( sshport || sshuser )
    {
        std::ostringstream ss;
        ss << "--rsh=ssh";
        if( sshport )
        {
            ss << " -p ";
            ss << sshport;
        }
        if( sshuser )
        {
            ss << " -l ";
            ss << sshuser;
        }
        ret.emplace_back( strdup( ss.str().c_str() ) );
    }

    if( options )
    {
        StringHelpers::split( options, std::back_inserter( ret ) );
    }

    if( push )
    {
        ret.emplace_back( strdup( ( m_objdir + "/" ).c_str() ) );
        ret.emplace_back( strdup( ( std::string( remote ) + "/" ).c_str() ) );
    }
    else
    {
        ret.emplace_back( strdup( ( std::string( remote ) + "/" ).c_str() ) );
        ret.emplace_back( strdup( ( m_objdir + "/" ).c_str() ) );
    }

    printf( "%s %s\n", push ? "Pushing to" : "Pulling from", remote );
    FreeConfigSet( cs );
    return ret;
}

bool Lard::ExecuteRsync( const std::vector<const char*>& cmd, const std::vector<const char*>& files ) const
{
    int fd[2];
    verify( pipe( fd ) == 0 );
    auto pid = fork();
    assert( pid != -1 );
    if( pid == 0 ) // child
    {
        close( fd[1] );
        dup2( fd[0], STDIN_FILENO );
        close( fd[0] );

        char** args = new char*[cmd.size()+1];
        auto ptr = args;
        for( auto& v : cmd )
        {
            *ptr++ = strdup( v );
        }
        *ptr = nullptr;
        if( execvp( "rsync", args ) == -1 )
        {
            exit( 1 );
        }
    }
    else // parent
    {
        close( fd[0] );
        for( auto& v : files )
        {
            write( fd[1], v, strlen( v ) + 1 );
        }
        close( fd[1] );
        int status;
        int ret = wait( &status );
        if( ret == -1 || !WIFEXITED( status ) || WEXITSTATUS( status ) != 0 )
        {
            fprintf( stderr, "Error executing rsync!\n" );
            return false;
        }
    }
    return true;
}

set_str Lard::ReferencedObjects( bool all, bool nowalk, const char* rev )
{
    set_str ret;
    ptr_set_str = &ret;

    auto cb = []( char* ptr ) {
        ptr_set_str->emplace( Buffer::Store( ptr + 12, 40 ) );
    };

    rev_info* revs = NewRevInfo();
    if( all )
    {
        AddRevAll( revs );
    }
    else if( rev )
    {
        if( AddRev( revs, rev ) != 0 )
        {
            fprintf( stderr, "Cannot resolve %s\n", rev );
            exit( 1 );
        }
    }
    else
    {
        AddRevHead( revs );
    }
    PrepareRevWalk( revs );
    GetFatObjectsFromRevs( revs, nowalk, cb );
    FreeRevs( revs );

    return ret;
}

set_str Lard::ReferencedObjectsCwd( const char** patterns )
{
    ParsePathspec( m_prefix.c_str(), patterns );
    if( ReadCache() < 0 )
    {
        fprintf( stderr, "index file corrupt\n" );
        exit( 1 );
    }

    set_str ret;
    ptr_set_str = &ret;

    auto cb = []( const char* fn, const char* localFn, const char* fileSha ) {
        const char* sha1 = GetFatObjectSha1( fn );
        if( !sha1 ) return;
        ptr_set_str->emplace( Buffer::Store( sha1, 40 ) );
    };

    ListFiles( cb );
    return ret;
}

static size_t s_glb_numblobs;
static size_t s_glb_numlarge;
static uint64_t s_glb_threshold;

map_strsize Lard::GenLargeBlobs( uint64_t threshold )
{
    map_strsize ret;
    ptr_map_strsize = &ret;
    s_glb_numblobs = 0;
    s_glb_numlarge = 0;
    s_glb_threshold = threshold;

    auto cb = []( char* ptr, size_t size ) {
        s_glb_numblobs++;
        if( size > s_glb_threshold )
        {
            s_glb_numlarge++;
            assert( ptr_map_strsize->find( ptr ) == ptr_map_strsize->end() );
            ptr_map_strsize->emplace( Buffer::Store( ptr ), size );
        }
    };

    const auto time0 = std::chrono::high_resolution_clock::now();
    rev_info* revs = NewRevInfo();
    AddRevAll( revs );
    PrepareRevWalk( revs );
    GetObjectsFromRevs( revs, cb );
    FreeRevs( revs );
    const auto time1 = std::chrono::high_resolution_clock::now();

    DBGPRINT( s_glb_numlarge << " of " << s_glb_numblobs << " blobs are > " << threshold << " bytes [elapsed: " << std::chrono::duration_cast<std::chrono::milliseconds>( time1 - time0 ).count() << "ms]" );

    return ret;
}

void Lard::Submodule( int argc, char** argv )
{
    if( argc < 1 )
    {
        printf( "Update fat files located in submodules.\n" );
        printf( "Usage:\n" );
        printf( "   git lard submodule update [-r|--recursive] [-i|--init]\n" );
        printf( "   git lard submodule init [-r|--recursive]\n" );

        return;
    }

    bool recursive = false;
    bool init = strcmp( argv[0], "init" ) == 0;

    for( int n=1; n<argc; n++ )
    {
        if( *argv[n] == '-' )
        {
            const char* param = argv[n];
            if( *(++param) == '-' )
            {
                ++param;
            }

            if( strcmp( param, "r" ) == 0 || strcmp( param, "recursive" ) == 0 )
            {
                recursive = true;
            }
            else if( strcmp( param, "i" ) == 0 || strcmp( param, "init" ) == 0 )
            {
                init = true;
            }
        }
    }

    Setup();

    if( init )
    {
        SubmoduleInit( recursive );
    }

    if( strcmp( argv[0], "update" ) == 0 )
    {
        SubmoduleUpdate( recursive );
    }
}

static std::vector<std::string>* ptr_links = nullptr;
std::vector<std::string> Lard::GetSubmodules()
{
    std::vector<std::string> links;
    ptr_links = &links;

    auto cb = []( const char* catalog ) {
        const auto path = std::string( GetGitWorkTree() ) + "/" + std::string( catalog );
        const auto cfgPath = path + "/.gitfat";

        struct stat stats;
        if( stat( cfgPath.c_str(), &stats ) == 0 )
        {
            ptr_links->emplace_back( catalog );
        }
    };

    GetLinks( cb );
    ptr_links = nullptr;
    return links;
}

void Lard::SubmoduleInit( bool recurse )
{
    char** args = new char*[ 3 + static_cast<unsigned int>( recurse ) ];
    unsigned int np = 0;
    args[np++] = strdup( m_commandName );
    args[np++] = strdup( "init" );
    if( recurse )
    {
        args[np++] = strdup( "-r" );
    }
    args[np] = nullptr;

    ExecuteOnSubmodules( args, "Initializing %s submodules.\n" );
}

void Lard::SubmoduleUpdate( bool recurse )
{
    char** args = new char*[ 3 + static_cast<unsigned int>( recurse ) ];
    unsigned int np = 0;
    args[np++] = strdup( m_commandName );
    args[np++] = strdup( "pull" );
    if( recurse )
    {
        args[np++] = strdup( "--recurse-submodules" );
    }
    args[np] = nullptr;

    ExecuteOnSubmodules( args, "Pulling %s submodules.\n" );
}

void Lard::ExecuteOnSubmodules( char** args, const char* msg )
{
    const std::vector<std::string>& submodules = GetSubmodules();
    if( submodules.empty() )
    {
        return;
    }

    const std::string workTree = GetGitWorkTree();
    printf( msg, workTree.c_str() );
    for( const auto& submodule : submodules )
    {
        pid_t pid = fork();
        if( pid == 0 ) //child
        {
            chdir( std::string( workTree + "/" + submodule ).c_str() );
            if( execvp( args[0], args ) == -1 )
            {
                DBGPRINT( "Executing worker for " << submodule << " failed!\n" );
                exit( 1 );
            }
        }
        else if( pid > 0 ) //parent
        {
            int status;
            int ret = wait( &status );
            if( ret == -1 || !WIFEXITED( status ) || WEXITSTATUS( status ) != 0 )
            {
                fprintf( stderr, "Error worker failed!\n" );
                return;
            }
        }
        else //fail
        {
            printf( "fork() failed!\n" );
            return;
        }
    }
}