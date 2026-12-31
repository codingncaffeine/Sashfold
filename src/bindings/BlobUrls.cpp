#include "bindings/BlobUrls.h"

#include "bindings/Internal.h"

#include <mutex>
#include <unordered_map>
#include <utility>

namespace sashfold::bindings {

namespace {

struct Kept {
    std::shared_ptr<BlobUrls::Entry const> entry;
    dom::Document const* document = nullptr;
};

struct Store {
    std::mutex mutex;
    std::unordered_map<std::string, Kept> kept;
};

// Never destroyed: a page's thread may still end while the process does.
Store& store()
{
    static Store* const the_store = new Store;
    return *the_store;
}

}

BlobUrls::~BlobUrls()
{
    std::lock_guard<std::mutex> const lock(store().mutex);
    std::erase_if(store().kept, [this](auto const& one) { return one.second.entry->maker == this; });
}

void BlobUrls::add(std::string address, Entry entry, dom::Document const* document)
{
    entry.maker = this;
    Kept kept { std::make_shared<Entry const>(std::move(entry)), document };
    std::lock_guard<std::mutex> const lock(store().mutex);
    store().kept.insert_or_assign(std::move(address), std::move(kept));
}

std::shared_ptr<BlobUrls::Entry const> BlobUrls::find(std::string const& address)
{
    std::lock_guard<std::mutex> const lock(store().mutex);
    auto const found = store().kept.find(address);
    return found == store().kept.end() ? nullptr : found->second.entry;
}

void BlobUrls::revoke(std::string const& address, net::Url const& origin, std::uint64_t opaque_origin)
{
    std::lock_guard<std::mutex> const lock(store().mutex);
    auto const found = store().kept.find(address);
    if (found != store().kept.end() && found->second.entry->origin.serialize_origin() == origin.serialize_origin()
        && found->second.entry->opaque_origin == opaque_origin)
        store().kept.erase(found);
}

void BlobUrls::document_gone(dom::Document const* document)
{
    std::lock_guard<std::mutex> const lock(store().mutex);
    std::erase_if(store().kept, [&](auto const& one) { return one.second.entry->maker == this && one.second.document == document; });
}

std::shared_ptr<BlobUrls::Entry const> blob_for(Realm::Internals& in, std::string const& address)
{
    std::shared_ptr<BlobUrls::Entry const> entry = BlobUrls::find(address);
    if (!entry || entry->maker == &in.agent.blob_urls)
        return entry;
    std::string const origin = entry->origin.serialize_origin();
    if (origin == in.origin_url.serialize_origin() && entry->opaque_origin == document_origin(in).opaque_id)
        return entry;
    std::optional<ExtensionContext> const whose = in.hooks.extension ? in.hooks.extension() : std::nullopt;
    return whose && !whose->user_script && whose->base_address == origin + "/" ? entry : nullptr;
}

}
