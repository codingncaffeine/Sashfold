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
    AskingSession(idb::Databases& kept, std::function<void(idb::Told const&)> tell)
        : m_connection(kept, [tell = std::move(tell)](std::vector<std::uint8_t> const& bytes) {
            WireReader reader(bytes.data(), bytes.size());
            idb::Told told;
            reader(told);
            if (reader.whole())
                tell(told);
        })
    {
    }

    idb::ask::Answer ask(idb::ask::Question const& question) override
    {
        std::vector<std::uint8_t> const bytes = m_connection.answer(encode_one_of(question));
        return decode_one_of<idb::ask::Answer>(bytes.data(), bytes.size()).value_or(idb::ask::Refused {});
    }

private:
    Connection m_connection;
};

class AskingDatabases final : public idb::Databases {
public:
    explicit AskingDatabases(std::shared_ptr<idb::Databases> kept)
        : m_kept(std::move(kept))
    {
    }
    std::unique_ptr<idb::Session> begin_session(std::function<void(idb::Told const&)> tell) override
    {
        return std::make_unique<AskingSession>(*m_kept, std::move(tell));
    }

private:
    std::shared_ptr<idb::Databases> m_kept;
};

}

std::shared_ptr<idb::Databases> asking_databases(std::shared_ptr<idb::Databases> kept)
{
    return std::make_shared<AskingDatabases>(std::move(kept));
}

}
