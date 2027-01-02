#include "ui/DatabasesDoor.h"

#include <iostream>
#include <optional>
#include <utility>

namespace sashfold::ui::databases {

Connection::Connection(idb::Databases& databases, std::function<void(std::vector<std::uint8_t>)> tell)
    : m_session(databases.begin_session([tell = std::move(tell)](idb::Told const& told) {
        WireWriter writer;
        writer(told);
        tell(writer.take());
    }))
{
}

std::vector<std::uint8_t> Connection::answer(std::vector<std::uint8_t> const& bytes)
{
    std::optional<idb::ask::Question> const question = decode_one_of<idb::ask::Question>(bytes.data(), bytes.size());
    if (!question) {
        std::cerr << "what a page asked of its databases could not be read (" << bytes.size() << " bytes)\n";
        return encode_one_of(idb::ask::Answer { idb::ask::Refused {} });
    }
    return encode_one_of(m_session->ask(*question));
}

namespace {

class AskingSession final : public idb::Session {
public:
    AskingSession(Opener const& open, std::function<void(idb::Told const&)> tell)
        : m_connection(open([tell = std::move(tell)](std::vector<std::uint8_t> const& bytes) {
            WireReader reader(bytes.data(), bytes.size());
            idb::Told told;
            reader(told);
            if (reader.whole())
                tell(told);
        }))
    {
    }

    idb::ask::Answer ask(idb::ask::Question const& question) override
    {
        std::vector<std::uint8_t> const bytes = m_connection->answer(encode_one_of(question));
        return decode_one_of<idb::ask::Answer>(bytes.data(), bytes.size()).value_or(idb::ask::Refused {});
    }

private:
    std::unique_ptr<Door> m_connection;
};

class AskingDatabases final : public idb::Databases {
public:
    explicit AskingDatabases(Opener open)
        : m_open(std::move(open))
    {
    }
    std::unique_ptr<idb::Session> begin_session(std::function<void(idb::Told const&)> tell) override
    {
        return std::make_unique<AskingSession>(m_open, std::move(tell));
    }

private:
    Opener const m_open;
};

}

std::shared_ptr<idb::Databases> asking_databases(std::shared_ptr<idb::Databases> kept)
{
    return asking_databases([kept = std::move(kept)](std::function<void(std::vector<std::uint8_t>)> tell) -> std::unique_ptr<Door> {
        return std::make_unique<Connection>(*kept, std::move(tell));
    });
}

std::shared_ptr<idb::Databases> asking_databases(Opener open) { return std::make_shared<AskingDatabases>(std::move(open)); }

}
