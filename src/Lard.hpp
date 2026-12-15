#ifndef __LARD_HPP__
#define __LARD_HPP__

#include <functional>
#include <stdint.h>
#include <sys/types.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "StringHelpers.hpp"

using set_str = std::unordered_set<const char*, StringHelpers::hash, StringHelpers::equal_to>;
using map_strsize = std::unordered_map<const char*, size_t, StringHelpers::hash, StringHelpers::equal_to>;

class Lard
{
public:
    // read( buf, len ) returns bytes read, 0 at end of input, -1 on error
    using ReadFn = std::function<ssize_t( char*, size_t )>;

    Lard( const char* commandName );
    ~Lard();

    void Init( int argc, char** argv );
    void Status( int argc, char** argv );
    void GC();
    void Verify();
    void Find( int argc, char** argv );
    void Clean();
    void Smudge();
    bool Checkout();
    void Pull( int argc, char** argv );
    void Push( int argc, char** argv );
    void IndexFilter( int argc, char** argv );

    void Submodule( int argc, char** argv );

private:
    void Setup();
    bool IsInitDone();
    void AssertInitDone();

    bool FilterClean( const ReadFn& read, FILE* out );
    void SubmoduleUpdate( bool recurse = false );
    void SubmoduleInit( bool recurse = false );
    void ExecuteOnSubmodules( char** args, const char* msg );
    std::vector<std::string> GetSubmodules();

    const char* CalcSha1( const char* ptr, size_t size ) const;
    const char* Sha1ToHex( const unsigned char sha1[20] ) const;

    // size is set to SIZE_MAX for legacy (v1) placeholders, which do not record it
    static bool Decode( const char* data, size_t len, const char*& sha1, size_t& size );
    static const char* Encode( const char* sha1, size_t size, size_t& len );
    static const char* GetFatObjectSha1( const char* fn, size_t* size = nullptr );
    const char* GetObjectFn( const char* sha1 ) const;

    std::vector<const char*> GetRsyncCommand( bool push ) const;
    bool ExecuteRsync( const std::vector<const char*>& cmd, const std::vector<const char*>& files ) const;

    set_str ReferencedObjects( bool all, bool nowalk, const char* rev );
    set_str ReferencedObjectsCwd( const char** patterns = nullptr );
    map_strsize GenLargeBlobs( uint64_t threshold );

    std::string m_prefix;
    std::string m_gitdir;
    std::string m_objdir;

    const char* m_commandName;
};

#endif
