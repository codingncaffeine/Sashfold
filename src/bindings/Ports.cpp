// Message ports whose two ends are in two processes. A PortChannel is what two
// agents of one process share; each of the two processes has one of its own for
// the channel, under the channel's name, in which the end that is not there is
// marked as away. What a port there is sent leaves as a PortDeed, by way of the
// browser's window, which knows the process that each end is in.

#include "bindings/Internal.h"

#include <map>
#include <mutex>
#include <utility>

namespace sashfold::bindings {

namespace {

struct Away {
    std::mutex mutex; // taken before a channel's
    std::uint64_t process = 0;
    std::uint64_t last = 0;
    std::function<void(PortDeed)> says;
    std::map<PortName, std::shared_ptr<PortChannel>> channels;
};

Away& away()
{
    static Away& is = *new Away; // (as all that is the process's: never let go)
    return is;
}

void say(PortDeed deed)
{
    std::function<void(PortDeed)> says;
    {
        std::lock_guard<std::mutex> const lock(away().mutex);
        says = away().says;
    }
    if (says)
        says(std::move(deed));
}

// Neither end is in this process, or there is nothing more to hear of it.
bool is_over(PortChannel& channel)
{
    std::lock_guard<std::mutex> const lock(channel.mutex);
    auto const gone = [](PortChannel::End const& end) { return end.away || end.closed; };
    return gone(channel.ends[0]) && gone(channel.ends[1]);
}

}

void set_ports_away(std::uint64_t process, std::function<void(PortDeed)> says)
{
    std::lock_guard<std::mutex> const lock(away().mutex);
    away().process = process;
    away().says = std::move(says);
}

PortEnd port_leaves(std::shared_ptr<PortChannel> const& channel, int end, std::deque<std::shared_ptr<SerializedMessage const>>& queued)
{
    Away& all = away();
    std::lock_guard<std::mutex> const lock(all.mutex);
    PortName name;
    {
        std::lock_guard<std::mutex> const own(channel->mutex);
        if (!channel->name)
            channel->name = PortName { all.process, ++all.last };
        name = *channel->name;
        PortChannel::End& leaves = channel->ends[end];
        leaves.away = true;
        leaves.wake = nullptr;
        queued.swap(leaves.queue);
    }
    all.channels[name] = channel;
    return { name, static_cast<std::uint8_t>(end) };
}

std::shared_ptr<PortChannel> port_arrives(PortEnd const& is, std::deque<std::shared_ptr<SerializedMessage const>> queued, bool other_closed)
{
    Away& all = away();
    std::lock_guard<std::mutex> const lock(all.mutex);
    std::shared_ptr<PortChannel>& channel = all.channels[is.of];
    if (!channel) {
        channel = std::make_shared<PortChannel>();
        channel->name = is.of;
        channel->ends[1 - is.end].away = true;
    }
    std::lock_guard<std::mutex> const own(channel->mutex);
    PortChannel::End& here = channel->ends[is.end];
    here.away = false;
    // (What it was sent since it left the other process may have come first.)
    here.queue.insert(here.queue.begin(), queued.begin(), queued.end());
    if (other_closed)
        channel->ends[1 - is.end].closed = true;
    return channel;
}

bool send_to_port_away(std::shared_ptr<PortChannel> const& channel, int end, std::shared_ptr<SerializedMessage const> const& message)
{
    PortDeed deed;
    {
        std::lock_guard<std::mutex> const lock(channel->mutex);
        if (!channel->ends[end].away || !channel->name)
            return false;
        if (channel->ends[end].closed)
            return true;
        deed.to = { *channel->name, static_cast<std::uint8_t>(end) };
    }
    deed.message = message_to_wire(*message, deed.ports);
    say(std::move(deed));
    return true;
}

void tell_port_away_closed(std::shared_ptr<PortChannel> const& channel, int end)
{
    PortDeed deed;
    {
        std::lock_guard<std::mutex> const lock(channel->mutex);
        if (!channel->name || !channel->ends[1 - end].away)
            return;
        deed.to = { *channel->name, static_cast<std::uint8_t>(1 - end) };
    }
    deed.closed = true;
    {
        std::lock_guard<std::mutex> const lock(away().mutex);
        away().channels.erase(deed.to.of);
    }
    say(std::move(deed));
}

void port_deed_came(PortDeed deed)
{
    std::shared_ptr<PortChannel> channel;
    {
        Away& all = away();
        std::lock_guard<std::mutex> const lock(all.mutex);
        auto const found = all.channels.find(deed.to.of);
        if (found != all.channels.end()) {
            channel = found->second;
        } else if (!deed.closed) {
            // The port itself is still on its way here, by a page's line.
            channel = std::make_shared<PortChannel>();
            channel->name = deed.to.of;
            channel->ends[1 - deed.to.end].away = true;
            all.channels[deed.to.of] = channel;
        }
    }
    if (!channel)
        return;
    std::shared_ptr<SerializedMessage const> const message = deed.closed ? nullptr : message_from_wire(deed.message);
    std::function<void()> wake;
    bool passed_on = false;
    {
        std::lock_guard<std::mutex> const lock(channel->mutex);
        PortChannel::End& here = channel->ends[deed.to.end];
        if (here.away) {
            passed_on = true; // it has gone on from here since
        } else if (deed.closed) {
            channel->ends[1 - deed.to.end].closed = true;
        } else if (!here.closed && message) {
            here.queue.push_back(message);
            wake = here.wake;
        }
    }
    if (passed_on) {
        // (Its ports were never this process's to say: they go as they came.)
        say(std::move(deed));
        return;
    }
    if (wake)
        wake();
    if (is_over(*channel)) {
        std::lock_guard<std::mutex> const lock(away().mutex);
        away().channels.erase(deed.to.of);
    }
}

}
