#include "ui/FilesDoor.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iostream>
#include <utility>

namespace sashfold::ui::files {

// --- The window's side ---

Connection::Connection(std::shared_ptr<fs::Storage> storage)
    : m_storage(std::move(storage))
{
}

std::shared_ptr<fs::Storage::Open> Connection::opened(std::uint64_t number)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_open.find(number);
    return found == m_open.end() ? nullptr : found->second;
}

Connection::Answered Connection::answer(std::vector<std::uint8_t> const& bytes)
{
    std::optional<Question> const question = decode_one_of<Question>(bytes.data(), bytes.size());
    Answer answer;
    std::shared_ptr<platform::HeldFile> with;
    if (!question) {
        std::cerr << "what a page asked of its files could not be read (" << bytes.size() << " bytes)\n";
    } else if (auto const* const of = std::get_if<KindOf>(&*question)) {
        answer = KindIs { m_storage->kind(of->path) };
    } else if (auto const* const create = std::get_if<Create>(&*question)) {
        answer = Went { m_storage->create(create->path, create->folder ? fs::Kind::Directory : fs::Kind::File) };
    } else if (auto const* const list = std::get_if<List>(&*question)) {
        Listed listed;
        if (auto entries = m_storage->list(list->path)) {
            listed.entries.emplace();
            for (auto& [name, kind] : *entries)
                listed.entries->push_back({ std::move(name), kind == fs::Kind::Directory });
        }
        answer = std::move(listed);
    } else if (auto const* const remove = std::get_if<Remove>(&*question)) {
        answer = Went { m_storage->remove(remove->path, remove->recursive) };
    } else if (auto const* const snapshot = std::get_if<Snapshot>(&*question)) {
        SnapshotIs is;
        if (auto file = m_storage->snapshot(snapshot->path))
            is = { true, file->size, file->modified, file->on_disk != nullptr, std::move(file->bytes) };
        answer = std::move(is);
    } else if (auto const* const as_it_was = std::get_if<OpenAsItWas>(&*question)) {
        OpenedAsItWas is;
        std::optional<fs::Storage::Snapshot> const now = m_storage->snapshot(as_it_was->path);
        if (!now) {
            is.gone = true;
        } else if (now->on_disk && now->size == as_it_was->size && now->modified == as_it_was->modified) {
            platform::FileAtHand::Opening opening = now->on_disk->open(platform::FileAtHand::As::ItWas);
            is.gone = opening.gone;
            with = std::move(opening.file);
        }
        answer = is;
    } else if (std::holds_alternative<Used>(*question)) {
        answer = Count { m_storage->used() };
    } else if (auto const* const open = std::get_if<Open>(&*question)) {
        Opened is;
        if (std::shared_ptr<fs::Storage::Open> file = m_storage->open(open->path, open->alone, open->keep, is.outcome)) {
            std::lock_guard<std::mutex> const lock(m_mutex);
            is.file = ++m_last;
            m_open.emplace(is.file, std::move(file));
        }
        answer = is;
    } else if (auto const* const read = std::get_if<Read>(&*question)) {
        if (std::shared_ptr<fs::Storage::Open> const file = opened(read->file); file && read->count <= part) {
            // (No more is set aside than there is to read.)
            std::uint64_t const size = file->size();
            Bytes is;
            is.bytes.resize(static_cast<std::size_t>(read->at >= size ? 0 : std::min<std::uint64_t>(read->count, size - read->at)));
            is.bytes.resize(file->read(read->at, is.bytes));
            answer = std::move(is);
        }
    } else if (auto const* const write = std::get_if<Write>(&*question)) {
        if (std::shared_ptr<fs::Storage::Open> const file = opened(write->file))
            answer = Went { file->write(write->at, write->bytes) };
    } else if (auto const* const truncate = std::get_if<Truncate>(&*question)) {
        if (std::shared_ptr<fs::Storage::Open> const file = opened(truncate->file))
            answer = Went { file->truncate(truncate->size) };
    } else if (auto const* const asked = std::get_if<OfFile>(&*question)) {
        if (std::shared_ptr<fs::Storage::Open> const file = opened(asked->file)) {
            switch (asked->what) {
            case OfFile::What::Size: answer = Count { file->size() }; break;
            case OfFile::What::Flush:
                file->flush();
                answer = Went { fs::Outcome::Done };
                break;
            case OfFile::What::Commit:
            case OfFile::What::Abandon:
                if (asked->what == OfFile::What::Commit) {
                    answer = Went { file->commit() };
                } else {
                    file->abandon();
                    answer = Went { fs::Outcome::Done };
                }
                std::lock_guard<std::mutex> const lock(m_mutex);
                m_open.erase(asked->file);
                break;
            }
        }
    }
    return { encode_one_of(answer), std::move(with) };
}

// --- The page's side ---

namespace {

template<typename Wanted>
Wanted ask(Connection& connection, Question const& question, Wanted otherwise = {}, std::shared_ptr<platform::HeldFile>* with = nullptr)
{
    Connection::Answered answered = connection.answer(encode_one_of(question));
    if (with)
        *with = std::move(answered.file);
    std::vector<std::uint8_t> const& bytes = answered.bytes;
    std::optional<Answer> answer = decode_one_of<Answer>(bytes.data(), bytes.size());
    Wanted* const wanted = answer ? std::get_if<Wanted>(&*answer) : nullptr;
    return wanted ? std::move(*wanted) : std::move(otherwise);
}

class AskingOpen final : public fs::Storage::Open {
public:
    AskingOpen(std::shared_ptr<Connection> connection, std::uint64_t number)
        : m_connection(std::move(connection))
        , m_number(number)
    {
    }
    ~AskingOpen() override { let_go(); }

    std::uint64_t size() override { return ask<Count>(*m_connection, OfFile { m_number, OfFile::What::Size }).count; }

    std::size_t read(std::uint64_t at, std::span<std::uint8_t> into) override
    {
        std::size_t done = 0;
        while (done < into.size()) {
            auto const wanted = static_cast<std::uint32_t>(std::min<std::size_t>(into.size() - done, part));
            Bytes const got = ask<Bytes>(*m_connection, Read { m_number, at + done, wanted });
            std::size_t const count = std::min<std::size_t>(got.bytes.size(), wanted);
            if (count > 0)
                std::memcpy(into.data() + done, got.bytes.data(), count);
            done += count;
            if (count < wanted)
                break;
        }
        return done;
    }

    fs::Outcome write(std::uint64_t at, std::span<std::uint8_t const> bytes) override
    {
        // All of it or none: room for what goes in parts is made first.
        if (bytes.size() > part) {
            if (at > fs::KeptStorage::quota)
                return fs::Outcome::Full;
            if (at + bytes.size() > size()) {
                if (fs::Outcome const room = truncate(at + bytes.size()); room != fs::Outcome::Done)
                    return room;
            }
        }
        do {
            std::span<std::uint8_t const> const now = bytes.first(std::min<std::size_t>(bytes.size(), part));
            fs::Outcome const went = ask<Went>(*m_connection, Write { m_number, at, { now.begin(), now.end() } }).outcome;
            if (went != fs::Outcome::Done)
                return went;
            at += now.size();
            bytes = bytes.subspan(now.size());
        } while (!bytes.empty());
        return fs::Outcome::Done;
    }

    fs::Outcome truncate(std::uint64_t size) override { return ask<Went>(*m_connection, Truncate { m_number, size }).outcome; }
    void flush() override { ask<Went>(*m_connection, OfFile { m_number, OfFile::What::Flush }); }

    fs::Outcome commit() override
    {
        return m_over.exchange(true) ? fs::Outcome::Failed : ask<Went>(*m_connection, OfFile { m_number, OfFile::What::Commit }).outcome;
    }
    void abandon() override { let_go(); }
    bool over() const override { return m_over; }

private:
    void let_go()
    {
        if (!m_over.exchange(true))
            ask<Went>(*m_connection, OfFile { m_number, OfFile::What::Abandon });
    }

    std::shared_ptr<Connection> m_connection;
    std::uint64_t m_number;
    std::atomic<bool> m_over = false;
};

// A file of the storage as a Snapshot found it.
class AskingFile final : public platform::FileAtHand {
public:
    AskingFile(std::shared_ptr<Connection> connection, OpenAsItWas question)
        : m_connection(std::move(connection))
        , m_question(std::move(question))
    {
    }
    Opening open(As) const override
    {
        Opening opening;
        opening.gone = ask<OpenedAsItWas>(*m_connection, m_question, {}, &opening.file).gone;
        return opening;
    }

private:
    std::shared_ptr<Connection> const m_connection;
    OpenAsItWas const m_question;
};

class AskingStorage final : public fs::Storage {
public:
    explicit AskingStorage(std::shared_ptr<Connection> connection)
        : m_connection(std::move(connection))
    {
    }

    fs::Kind kind(fs::Path const& path) override { return ask<KindIs>(*m_connection, KindOf { path }).kind; }
    fs::Outcome create(fs::Path const& path, fs::Kind kind) override
    {
        return ask<Went>(*m_connection, Create { path, kind == fs::Kind::Directory }).outcome;
    }
    std::optional<std::vector<std::pair<std::string, fs::Kind>>> list(fs::Path const& path) override
    {
        Listed listed = ask<Listed>(*m_connection, List { path });
        if (!listed.entries)
            return std::nullopt;
        std::vector<std::pair<std::string, fs::Kind>> out;
        out.reserve(listed.entries->size());
        for (Listed::One& one : *listed.entries)
            out.emplace_back(std::move(one.name), one.folder ? fs::Kind::Directory : fs::Kind::File);
        return out;
    }
    fs::Outcome remove(fs::Path const& path, bool recursive) override { return ask<Went>(*m_connection, Remove { path, recursive }).outcome; }
    std::optional<Snapshot> snapshot(fs::Path const& path) override
    {
        SnapshotIs is = ask<SnapshotIs>(*m_connection, files::Snapshot { path });
        if (!is.there)
            return std::nullopt;
        std::shared_ptr<platform::FileAtHand const> on_disk;
        if (is.on_disk)
            on_disk = std::make_shared<AskingFile>(m_connection, OpenAsItWas { path, is.size, is.modified });
        return Snapshot { is.size, is.modified, std::move(on_disk), std::move(is.bytes) };
    }
    std::shared_ptr<fs::Storage::Open> open(fs::Path const& path, bool alone, bool keep, fs::Outcome& outcome) override
    {
        Opened const is = ask<Opened>(*m_connection, files::Open { path, alone, keep });
        outcome = is.outcome;
        return is.file != 0 ? std::make_shared<AskingOpen>(m_connection, is.file) : nullptr;
    }
    std::uint64_t used() override { return ask<Count>(*m_connection, Used {}).count; }

private:
    std::shared_ptr<Connection> m_connection;
};

}

std::shared_ptr<fs::Storage> asking_storage(std::shared_ptr<Connection> connection)
{
    return std::make_shared<AskingStorage>(std::move(connection));
}

}
