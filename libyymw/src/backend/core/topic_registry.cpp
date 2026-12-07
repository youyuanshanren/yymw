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
#include <utility>

namespace yymw {
namespace core {

std::uint64_t TopicRegistry::add_local(
    const std::string& pattern,
    const SubInfo& qos,
    std::function<void( const Message& )> handler,
    std::shared_ptr<Lane> lane )
{
    std::lock_guard<std::mutex> lk( m_ );
    auto s     = std::make_shared<LocalSub>();
    s->id      = next_id_++;
    s->pattern = pattern;
    s->matcher.compile( pattern );
    s->qos     = qos;
    s->handler = std::move( handler );
    s->lane    = std::move( lane );
    locals_.push_back( s );
    return s->id;
}

void TopicRegistry::remove_local( std::uint64_t id )
{
    std::lock_guard<std::mutex> lk( m_ );
    locals_.erase( std::remove_if( locals_.begin(),
                                   locals_.end(),
                                   [ id ]( const std::shared_ptr<LocalSub>& s )
                                   { return s->id == id; } ),
                   locals_.end() );
}

std::vector<std::shared_ptr<LocalSub>> TopicRegistry::match_local(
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

std::vector<std::shared_ptr<LocalSub>> TopicRegistry::all_local()
{
    std::lock_guard<std::mutex> lk( m_ );
    return locals_;
}

void TopicRegistry::add_local_pub( const std::string& topic )
{
    std::lock_guard<std::mutex> lk( m_ );
    local_pubs_[ topic ] += 1;
}

void TopicRegistry::remove_local_pub( const std::string& topic )
{
    std::lock_guard<std::mutex> lk( m_ );
    auto it = local_pubs_.find( topic );
    if ( it == local_pubs_.end() )
    {
        return;
    }
    if ( --it->second == 0 )
    {
        local_pubs_.erase( it );
    }
}

std::vector<std::string> TopicRegistry::all_local_pubs()
{
    std::lock_guard<std::mutex> lk( m_ );
    std::vector<std::string> out;
    out.reserve( local_pubs_.size() );
    for ( auto& kv : local_pubs_ )
    {
        out.push_back( kv.first );
    }
    return out;
}

void TopicRegistry::add_remote( const std::string& node_id,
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

void TopicRegistry::remove_remote( const std::string& node_id,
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

void TopicRegistry::clear_remote( const std::string& node_id )
{
    std::lock_guard<std::mutex> lk( m_ );
    remotes_.erase( node_id );
}

std::vector<std::string> TopicRegistry::peers_matching(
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

void TopicRegistry::clear_all()
{
    std::lock_guard<std::mutex> lk( m_ );
    locals_.clear();
    remotes_.clear();
}

}  // namespace core
}  // namespace yymw
