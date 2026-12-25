/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   自研 core 后端：topic_registry.cpp
 * @file    topic_registry.cpp
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#include "topic_registry.h"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace yymw {
namespace core {

std::uint64_t TopicRegistry::addLocal(
    const std::string& pattern,
    const SubInfo& qos,
    std::function<void( const Message& )> handler,
    std::shared_ptr<Lane> lane,
    bool remote_only )
{
    std::lock_guard<std::mutex> lk( m_ );
    auto s          = std::make_shared<LocalSub>();
    s->id           = next_id_++;
    s->pattern      = pattern;
    s->matcher.compile( pattern );
    s->qos          = qos;
    s->handler      = std::move( handler );
    s->lane         = std::move( lane );
    s->remote_only  = remote_only;
    locals_.push_back( s );
    return s->id;
}

void TopicRegistry::removeLocal( std::uint64_t id )
{
    std::lock_guard<std::mutex> lk( m_ );
    locals_.erase( std::remove_if( locals_.begin(),
                                   locals_.end(),
                                   [ id ]( const std::shared_ptr<LocalSub>& s )
                                   { return s->id == id; } ),
                   locals_.end() );
}

std::vector<std::shared_ptr<LocalSub>> TopicRegistry::matchLocal(
    const std::string& topic )
{
    std::lock_guard<std::mutex> lk( m_ );
    std::vector<std::shared_ptr<LocalSub>> out;
    for ( auto& s : locals_ )
    {
        if ( s->matcher.match( topic ) )
        {
            out.push_back( s );
        }
    }
    return out;
}

std::vector<std::shared_ptr<LocalSub>> TopicRegistry::allLocal()
{
    std::lock_guard<std::mutex> lk( m_ );
    return locals_;
}

void TopicRegistry::addLocalPub( const std::string& topic )
{
    addLocalPub( topic, PubScope::All );
}

void TopicRegistry::addLocalPub( const std::string& topic, PubScope scope )
{
    const auto key = std::make_pair(
        topic, static_cast<std::uint8_t>( scope ) );
    std::lock_guard<std::mutex> lk( m_ );
    local_pubs_[ key ] += 1;
}

void TopicRegistry::removeLocalPub( const std::string& topic )
{
    removeLocalPub( topic, PubScope::All );
}

void TopicRegistry::removeLocalPub( const std::string& topic, PubScope scope )
{
    const auto key = std::make_pair(
        topic, static_cast<std::uint8_t>( scope ) );
    std::lock_guard<std::mutex> lk( m_ );
    auto it = local_pubs_.find( key );
    if ( it == local_pubs_.end() )
    {
        return;
    }
    if ( --it->second == 0 )
    {
        local_pubs_.erase( it );
    }
}

std::vector<std::string> TopicRegistry::allLocalPubs()
{
    std::lock_guard<std::mutex> lk( m_ );
    std::unordered_set<std::string> uniq;
    std::vector<std::string> out;
    out.reserve( local_pubs_.size() );
    for ( auto& kv : local_pubs_ )
    {
        if ( uniq.insert( kv.first.first ).second )
        {
            out.push_back( kv.first.first );
        }
    }
    return out;
}

std::vector<std::string> TopicRegistry::hostLocalPubs()
{
    std::lock_guard<std::mutex> lk( m_ );
    std::unordered_set<std::string> uniq;
    std::vector<std::string> out;
    for ( auto& kv : local_pubs_ )
    {
        if ( ( kv.first.second
               & static_cast<std::uint8_t>( PubScope::Host ) )
                 != 0
             && uniq.insert( kv.first.first ).second )
        {
            out.push_back( kv.first.first );
        }
    }
    return out;
}

std::vector<std::string> TopicRegistry::remoteLocalPubs()
{
    std::lock_guard<std::mutex> lk( m_ );
    std::unordered_set<std::string> uniq;
    std::vector<std::string> out;
    for ( auto& kv : local_pubs_ )
    {
        if ( ( kv.first.second
               & static_cast<std::uint8_t>( PubScope::Remote ) )
                 != 0
             && uniq.insert( kv.first.first ).second )
        {
            out.push_back( kv.first.first );
        }
    }
    return out;
}

void TopicRegistry::addRemote( const std::string& node_id,
                                const SubInfo& info )
{
    std::lock_guard<std::mutex> lk( m_ );
    auto& v = remotes_[ node_id ];
    for ( auto& e : v )
    {
        if ( e.info.pattern == info.pattern )
        {
            e.info = info;
            e.matcher.compile( info.pattern );
            return;
        }
    }
    RemoteEntry e;
    e.info = info;
    e.matcher.compile( info.pattern );
    v.push_back( std::move( e ) );
}

void TopicRegistry::removeRemote( const std::string& node_id,
                                   const std::string& pattern )
{
    std::lock_guard<std::mutex> lk( m_ );
    auto it = remotes_.find( node_id );
    if ( it == remotes_.end() )
    {
        return;
    }
    it->second.erase( std::remove_if( it->second.begin(),
                                      it->second.end(),
                                      [ & ]( const RemoteEntry& e )
                                      { return e.info.pattern == pattern; } ),
                      it->second.end() );
    if ( it->second.empty() )
    {
        remotes_.erase( it );
    }
}

void TopicRegistry::clearRemote( const std::string& node_id )
{
    std::lock_guard<std::mutex> lk( m_ );
    remotes_.erase( node_id );
}

std::vector<std::string> TopicRegistry::peersMatching(
    const std::string& topic )
{
    std::lock_guard<std::mutex> lk( m_ );
    std::vector<std::string> out;
    for ( auto& kv : remotes_ )
    {
        for ( auto& e : kv.second )
        {
            if ( e.matcher.match( topic ) )
            {
                out.push_back( kv.first );
                break;
            }
        }
    }
    return out;
}

std::vector<std::string> TopicRegistry::allRemotePatterns()
{
    std::lock_guard<std::mutex> lk( m_ );
    std::vector<std::string> out;
    std::unordered_set<std::string> uniq;
    for ( auto& kv : remotes_ )
    {
        for ( auto& e : kv.second )
        {
            if ( uniq.insert( e.info.pattern ).second )
            {
                out.push_back( e.info.pattern );
            }
        }
    }
    return out;
}

int TopicRegistry::patternRemoteCount( const std::string& pattern )
{
    std::lock_guard<std::mutex> lk( m_ );
    int n = 0;
    for ( auto& kv : remotes_ )
    {
        for ( auto& e : kv.second )
        {
            if ( e.info.pattern == pattern )
            {
                ++n;
                break;
            }
        }
    }
    return n;
}

void TopicRegistry::clearAll()
{
    std::lock_guard<std::mutex> lk( m_ );
    locals_.clear();
    remotes_.clear();
}

}  // namespace core
}  // namespace yymw
