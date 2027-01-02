#include "ext/Mirror.h"

#include "core/Wire.h"

namespace sashfold::ext {

namespace {

template<typename Wire> void patterns(Wire& wire, std::vector<MatchPattern>& list)
{
    std::vector<std::string> texts;
    if constexpr (!Wire::reads) {
        for (MatchPattern const& one : list)
            texts.push_back(one.text());
    }
    wire(texts);
    if constexpr (Wire::reads) {
        list.clear();
        for (std::string const& text : texts) {
            std::optional<MatchPattern> pattern = MatchPattern::parse(text);
            if (!pattern)
                return wire.refuse();
            list.push_back(std::move(*pattern));
        }
    }
}

struct Entry {
    Installed is;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(is.id);
        wire.word(is.flavor, Flavor::Firefox);
        wire(is.host, is.name, is.version);
        wire.word(is.container, Container::Crx);
        wire(is.manifest_version, is.enabled, is.private_allowed, is.private_refused, is.revision, is.granted.permissions);
        patterns(wire, is.granted.origins);
    }
};

struct Part {
    RegisteredScript::Part is;
    template<typename Wire> void fields(Wire& wire) { wire(is.code, is.text); }
};

struct Script {
    RegisteredScript is;
    template<typename Wire> void fields(Wire& wire)
    {
        ContentScript& how = is.script;
        wire(is.id, is.user, is.persist, is.own_world, is.prepared, is.metadata, is.world_id);
        patterns(wire, how.matches);
        patterns(wire, how.exclude_matches);
        wire(how.include_globs, how.exclude_globs);
        wire.word(how.run_at, RunAt::DocumentIdle);
        wire.word(how.world, ScriptWorld::Main);
        wire(how.all_frames, how.match_about_blank, how.match_origin_as_fallback);
        parts(wire, is.js);
        parts(wire, is.css);
    }
    template<typename Wire> static void parts(Wire& wire, std::vector<RegisteredScript::Part>& list)
    {
        std::vector<Part> said;
        if constexpr (!Wire::reads) {
            for (RegisteredScript::Part const& one : list)
                said.push_back({ one });
        }
        wire(said);
        if constexpr (Wire::reads) {
            list.clear();
            for (Part& one : said)
                list.push_back(std::move(one.is));
        }
    }
};

struct World {
    Scripts::World is;
    template<typename Wire> void fields(Wire& wire) { wire(is.messaging, is.csp); }
};

struct Said {
    Entry entry;
    std::vector<Script> scripts;
    std::map<std::string, World> worlds;
    template<typename Wire> void fields(Wire& wire) { wire(entry, scripts, worlds); }
};

}

Mirror mirror_of(Store& store)
{
    Mirror mirror;
    mirror.locale = store.locale();
    mirror.testing = store.testing();
    for (Installed& entry : store.list()) {
        if (!entry.enabled)
            continue;
        entry.path.clear();
        Scripts::Registered registered = store.scripts().registered(entry.id);
        mirror.extensions.push_back({ std::move(entry), std::move(registered) });
    }
    return mirror;
}

std::vector<std::uint8_t> encode(Mirror const& mirror)
{
    std::vector<Said> all;
    for (Mirror::One const& one : mirror.extensions) {
        Said said { { one.entry }, {}, {} };
        for (RegisteredScript const& script : one.registered.scripts)
            said.scripts.push_back({ script });
        for (auto const& [name, world] : one.registered.worlds)
            said.worlds.emplace(name, World { world });
        all.push_back(std::move(said));
    }
    WireWriter writer;
    writer(mirror.locale, mirror.testing, all);
    return writer.take();
}

std::optional<Mirror> decode_mirror(std::vector<std::uint8_t> const& bytes)
{
    Mirror mirror;
    std::vector<Said> all;
    WireReader reader(bytes.data(), bytes.size());
    reader(mirror.locale, mirror.testing, all);
    if (!reader.whole())
        return std::nullopt;
    for (Said& said : all) {
        Mirror::One one;
        one.entry = std::move(said.entry.is);
        for (Script& script : said.scripts)
            one.registered.scripts.push_back(std::move(script.is));
        for (auto& [name, world] : said.worlds)
            one.registered.worlds.emplace(name, std::move(world.is));
        mirror.extensions.push_back(std::move(one));
    }
    return mirror;
}

}
