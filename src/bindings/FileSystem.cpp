// The File System Standard (https://fs.spec.whatwg.org/): what a script has
// of its origin's own files — navigator.storage.getDirectory(), the handles
// of folders and files, the stream that writes a file, and a dedicated
// worker's access handle. The files themselves are storage/FileSystem.h's.
//
// Everything is answered at once, in promises already settled: the files are
// small and near, and what is large is read when a script reads the File.
// The interfaces are made when a script first looks at one.

#include "bindings/Internal.h"
#include "platform/FileChooser.h"
#include "storage/FileSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sashfold::bindings {

namespace {

// A FileSystemHandle: an entry's place, whether or not there is one there.
class FileSystemHandleObject final : public js::Object {
public:
    FileSystemHandleObject(js::Object* prototype, std::shared_ptr<fs::Storage> of, fs::Path at, fs::Kind what)
        : Object(prototype, Class::Host)
        , storage(std::move(of))
        , path(std::move(at))
        , kind(what)
    {
    }
    std::string name() const { return path.empty() ? std::string() : path.back(); }

    std::shared_ptr<fs::Storage> storage;
    fs::Path path;
    fs::Kind kind;
};

// The iterator of a folder's entries (WebIDL's asynchronous iterator).
class DirectoryIteratorObject final : public js::Object {
public:
    enum class Gives : std::uint8_t { Entries, Keys, Values };
    DirectoryIteratorObject(js::Object* prototype, FileSystemHandleObject const& folder, Gives what)
        : Object(prototype, Class::Host)
        , storage(folder.storage)
        , path(folder.path)
        , gives(what)
    {
    }
    std::shared_ptr<fs::Storage> storage;
    fs::Path path;
    Gives gives;
    std::optional<std::string> last; // the entry given last: the next is the one after it by name
    bool finished = false;
};

class SyncAccessHandleObject final : public js::Object {
public:
    SyncAccessHandleObject(js::Object* prototype, std::shared_ptr<fs::Storage::Open> opened)
        : Object(prototype, Class::Host)
        , file(std::move(opened))
    {
    }
    std::shared_ptr<fs::Storage::Open> file;
    std::uint64_t cursor = 0;
};

constexpr std::array<std::string_view, 4> interface_names = {
    "FileSystemHandle", "FileSystemFileHandle", "FileSystemDirectoryHandle", "FileSystemWritableFileStream"
};
constexpr std::string_view access_handle_name = "FileSystemSyncAccessHandle";
constexpr std::string_view iterator_name = "FileSystemDirectoryHandle AsyncIterator";

void load_file_system(Realm::Internals& in);

std::string storage_origin(Realm::Internals const& in)
{
    std::string const origin = in.origin_url.scheme == "file" ? std::string("file://") : in.origin_url.serialize_origin();
    return origin == "null" || (in.sandbox_flags & sandboxing::origin) != 0 ? std::string() : origin;
}

// The exception for what the storage could not do.
Native throw_outcome(Realm::Internals& in, fs::Outcome const outcome)
{
    switch (outcome) {
    case fs::Outcome::NotFound:
        return in.throw_dom_exception("NotFoundError", "A requested file or directory could not be found at the time an operation was processed.");
    case fs::Outcome::WrongKind:
        return in.throw_dom_exception("TypeMismatchError", "The path supplied exists, but was not an entry of requested type.");
    case fs::Outcome::NotEmpty:
        return in.throw_dom_exception("InvalidModificationError", "The object can not be modified in this way.");
    case fs::Outcome::Locked:
        return in.throw_dom_exception("NoModificationAllowedError", "The file is open for writing elsewhere, or is being changed.");
    case fs::Outcome::Full:
        return in.throw_dom_exception("QuotaExceededError", "The operation failed because it would cause the application to exceed its storage quota.");
    case fs::Outcome::Done:
    case fs::Outcome::Failed:
        break;
    }
    return in.throw_dom_exception("InvalidStateError", "The operation could not be completed.");
}

// What a function answered as a promise: resolved with it, or rejected with
// what it threw.
Native settled(js::Interpreter& interp, Native const& answer)
{
    if (answer)
        return resolved_promise(interp, *answer);
    if (interp.terminated())
        return std::nullopt;
    return rejected_promise(interp, interp.take_exception());
}

FileSystemHandleObject* handle_of(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<FileSystemHandleObject*>(value.as_object()) : nullptr;
}

js::Value make_handle(Realm::Internals& in, std::shared_ptr<fs::Storage> storage, fs::Path path, fs::Kind const kind)
{
    load_file_system(in);
    js::Object* const prototype = in.prototype(kind == fs::Kind::File ? "FileSystemFileHandle" : "FileSystemDirectoryHandle");
    return js::Value::object(in.interpreter.heap().allocate<FileSystemHandleObject>(prototype, std::move(storage), std::move(path), kind));
}

std::optional<std::string> usv_string(js::Interpreter& interp, js::Value const& value)
{
    std::optional<js::JsString*> const text = interp.to_string(value);
    return text ? std::optional<std::string>(encode_utf8((*text)->view())) : std::nullopt;
}

// A dictionary's member, undefined where it is not given; a dictionary that
// is no object is a TypeError.
std::optional<js::Value> member(js::Interpreter& interp, js::Value const& options, std::string_view name)
{
    if (options.is_nullish())
        return js::Value::undefined();
    if (!options.is_object())
        return interp.throw_type_error("The provided value is not of type 'object'.");
    return interp.get(options, interp.key(name));
}

std::optional<bool> flag(js::Interpreter& interp, js::Value const& options, std::string_view name)
{
    std::optional<js::Value> const value = member(interp, options, name);
    return value ? std::optional<bool>(js::Interpreter::to_boolean(*value)) : std::nullopt;
}

// WebIDL's unsigned long long, [EnforceRange] or taken modulo 2^64.
std::optional<std::uint64_t> to_unsigned(js::Interpreter& interp, js::Value const& value, bool const enforce)
{
    std::optional<double> const number = interp.to_number(value);
    if (!number)
        return std::nullopt;
    double const whole = std::trunc(*number);
    if (enforce) {
        if (!std::isfinite(whole) || whole < 0 || whole > 9007199254740991.0) {
            (void)interp.throw_type_error("Value is outside the 'unsigned long long' value range.");
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(whole);
    }
    if (!std::isfinite(whole))
        return 0;
    double const wrapped = std::fmod(whole, 18446744073709551616.0);
    return wrapped < 0 ? 0 - static_cast<std::uint64_t>(-wrapped) : static_cast<std::uint64_t>(wrapped);
}

// --- Folders -------------------------------------------------------------------------------

// The path of an entry of `folder`; a name no entry can have is a TypeError.
std::optional<fs::Path> entry_path(js::Interpreter& interp, FileSystemHandleObject const& folder, js::Value const& given)
{
    std::optional<std::string> const name = usv_string(interp, given);
    if (!name)
        return std::nullopt;
    if (name->empty() || *name == "." || *name == ".." || name->find('/') != std::string::npos) {
        (void)interp.throw_type_error("Name is not allowed.");
        return std::nullopt;
    }
    fs::Path path = folder.path;
    path.push_back(*name);
    return path;
}

Native get_entry(js::Interpreter& interp, js::Value const& this_value, Args args, fs::Kind const kind)
{
    FileSystemHandleObject const* const folder = handle_of(this_value);
    if (folder == nullptr || folder->kind != fs::Kind::Directory)
        return interp.throw_type_error("Illegal invocation");
    std::optional<std::string> const name = usv_string(interp, js::argument(args, 0));
    if (!name)
        return std::nullopt;
    std::optional<bool> const create = flag(interp, js::argument(args, 1), "create");
    if (!create)
        return std::nullopt;
    std::optional<fs::Path> path = entry_path(interp, *folder, interp.root(js::Value::string(interp.string(std::string_view(*name)))));
    if (!path)
        return std::nullopt;
    Realm::Internals& in = internals_of(interp);
    fs::Outcome outcome = fs::Outcome::Done;
    if (*create) {
        outcome = folder->storage->create(*path, kind);
    } else if (fs::Kind const there = folder->storage->kind(*path); there != kind) {
        outcome = there == fs::Kind::None ? fs::Outcome::NotFound : fs::Outcome::WrongKind;
    }
    if (outcome != fs::Outcome::Done)
        return throw_outcome(in, outcome);
    return make_handle(in, folder->storage, std::move(*path), kind);
}

Native remove_entry(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    FileSystemHandleObject const* const folder = handle_of(this_value);
    if (folder == nullptr || folder->kind != fs::Kind::Directory)
        return interp.throw_type_error("Illegal invocation");
    std::optional<fs::Path> const path = entry_path(interp, *folder, js::argument(args, 0));
    if (!path)
        return std::nullopt;
    std::optional<bool> const recursive = flag(interp, js::argument(args, 1), "recursive");
    if (!recursive)
        return std::nullopt;
    fs::Outcome const outcome = folder->storage->remove(*path, *recursive);
    return outcome == fs::Outcome::Done ? Native(js::Value::undefined()) : throw_outcome(internals_of(interp), outcome);
}

Native resolve_entry(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    FileSystemHandleObject const* const folder = handle_of(this_value);
    FileSystemHandleObject const* const entry = handle_of(js::argument(args, 0));
    if (folder == nullptr || folder->kind != fs::Kind::Directory)
        return interp.throw_type_error("Illegal invocation");
    if (entry == nullptr)
        return interp.throw_type_error("parameter 1 is not of type 'FileSystemHandle'.");
    if (entry->storage != folder->storage || entry->path.size() < folder->path.size()
        || !std::equal(folder->path.begin(), folder->path.end(), entry->path.begin()))
        return js::Value::null();
    auto* const names = interp.heap().allocate<js::ArrayObject>(interp.intrinsics().array_prototype);
    interp.root(js::Value::object(names));
    for (std::size_t i = folder->path.size(); i < entry->path.size(); ++i) {
        js::Value const name = interp.root(js::Value::string(interp.string(std::string_view(entry->path[i]))));
        if (!interp.create_data_property(*names, interp.key(std::to_string(i - folder->path.size())), name))
            return std::nullopt;
    }
    return js::Value::object(names);
}

template<DirectoryIteratorObject::Gives gives>
Native iterate(js::Interpreter& interp, js::Value const& this_value, Args)
{
    FileSystemHandleObject const* const folder = handle_of(this_value);
    if (folder == nullptr || folder->kind != fs::Kind::Directory)
        return interp.throw_type_error("Illegal invocation");
    js::Object* const prototype = internals_of(interp).same_objects[std::string(iterator_name)];
    return js::Value::object(interp.heap().allocate<DirectoryIteratorObject>(prototype, *folder, gives));
}

DirectoryIteratorObject* iterator_of(js::Value const& value)
{
    return value.is_object() ? dynamic_cast<DirectoryIteratorObject*>(value.as_object()) : nullptr;
}

Native next_entry(js::Interpreter& interp, js::Value const& this_value, Args)
{
    using Gives = DirectoryIteratorObject::Gives;
    DirectoryIteratorObject* const iterator = iterator_of(this_value);
    if (iterator == nullptr)
        return interp.throw_type_error("Illegal invocation");
    Realm::Internals& in = internals_of(interp);
    if (iterator->finished)
        return js::Value::object(interp.create_iter_result(js::Value::undefined(), true));
    auto const entries = iterator->storage->list(iterator->path);
    if (!entries) {
        iterator->finished = true;
        return throw_outcome(in, fs::Outcome::NotFound);
    }
    auto const found = std::find_if(entries->begin(), entries->end(), [&](auto const& entry) { return !iterator->last || entry.first > *iterator->last; });
    if (found == entries->end()) {
        iterator->finished = true;
        return js::Value::object(interp.create_iter_result(js::Value::undefined(), true));
    }
    auto const& [name, kind] = *found;
    iterator->last = name;
    js::Value const key = interp.root(js::Value::string(interp.string(std::string_view(name))));
    if (iterator->gives == Gives::Keys)
        return js::Value::object(interp.create_iter_result(key, false));
    fs::Path path = iterator->path;
    path.push_back(name);
    js::Value const handle = interp.root(make_handle(in, iterator->storage, std::move(path), kind));
    if (iterator->gives == Gives::Values)
        return js::Value::object(interp.create_iter_result(handle, false));
    auto* const pair = interp.heap().allocate<js::ArrayObject>(interp.intrinsics().array_prototype);
    js::Value const both = interp.root(js::Value::object(pair));
    if (!interp.create_data_property(*pair, interp.key("0"), key) || !interp.create_data_property(*pair, interp.key("1"), handle))
        return std::nullopt;
    return js::Value::object(interp.create_iter_result(both, false));
}

Native end_iteration(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    DirectoryIteratorObject* const iterator = iterator_of(this_value);
    if (iterator == nullptr)
        return interp.throw_type_error("Illegal invocation");
    iterator->finished = true;
    return js::Value::object(interp.create_iter_result(js::argument(args, 0), true));
}

// --- Files -----------------------------------------------------------------------------------

Native get_file(js::Interpreter& interp, js::Value const& this_value, Args)
{
    FileSystemHandleObject const* const handle = handle_of(this_value);
    if (handle == nullptr || handle->kind != fs::Kind::File)
        return interp.throw_type_error("Illegal invocation");
    Realm::Internals& in = internals_of(interp);
    std::optional<fs::Storage::Snapshot> file = handle->storage->snapshot(handle->path);
    if (!file)
        return throw_outcome(in, fs::Outcome::NotFound);
    auto* const object = interp.heap().allocate<BlobObject>(in.prototype("File"));
    object->is_file = true;
    object->name = handle->name();
    object->type = platform::type_of_file(object->name);
    object->last_modified = std::floor(file->modified * 1000.0);
    if (!file->on_disk) {
        object->bytes() = std::move(file->bytes);
        object->filled();
    } else
        object->back_by_file(std::move(file->on_disk), 0, file->size);
    return js::Value::object(object);
}

std::shared_ptr<fs::Storage::Open> open_file(Realm::Internals& in, FileSystemHandleObject const& handle, bool const alone, bool const keep)
{
    fs::Outcome outcome = fs::Outcome::Done;
    std::shared_ptr<fs::Storage::Open> file = handle.storage->open(handle.path, alone, keep, outcome);
    if (!file) {
        (void)throw_outcome(in, outcome);
        return nullptr;
    }
    // What a realm has open is let go when the realm ends.
    std::erase_if(in.open_files, [](std::weak_ptr<fs::Storage::Open> const& one) { return one.expired(); });
    in.open_files.push_back(file);
    return file;
}

// A writable stream's place in its file.
struct Writing {
    std::shared_ptr<fs::Storage::Open> file;
    std::uint64_t cursor = 0;
};

// The bytes a chunk's data stands for: a buffer's, a Blob's, or a string's.
std::optional<std::vector<std::uint8_t>> data_bytes(js::Interpreter& interp, js::Value const& data)
{
    if (std::optional<std::span<std::uint8_t const>> const bytes = buffer_source_bytes(data))
        return std::vector<std::uint8_t>(bytes->begin(), bytes->end());
    if (auto* const blob = data.is_object() ? dynamic_cast<BlobObject*>(data.as_object()) : nullptr) {
        if (blob->on_disk()) {
            platform::FileAtHand::Opening const opening = blob->on_disk()->file->open(platform::FileAtHand::As::ItWas);
            if (!opening.file) {
                (void)internals_of(interp).throw_dom_exception(opening.gone ? "NotFoundError" : "NotReadableError", "The requested file could not be read.");
                return std::nullopt;
            }
        }
        return blob->bytes();
    }
    std::optional<std::string> const text = usv_string(interp, data);
    if (!text)
        return std::nullopt;
    return std::vector<std::uint8_t>(text->begin(), text->end());
}

// The standard's "write a chunk".
Native write_chunk(js::Interpreter& interp, Writing& writing, js::Value const& chunk)
{
    Realm::Internals& in = internals_of(interp);
    auto const refused = [&](std::string_view what) { return in.throw_dom_exception("SyntaxError", "Invalid params passed. " + std::string(what)); };
    bool const plain = !chunk.is_nullish()
        && (!chunk.is_object() || buffer_source_bytes(chunk) || dynamic_cast<BlobObject*>(chunk.as_object()) != nullptr);
    std::string command = "write";
    std::optional<js::Value> data = chunk;
    std::optional<js::Value> position = js::Value::undefined();
    std::optional<js::Value> size = js::Value::undefined();
    std::uint64_t at = 0;
    std::uint64_t length = 0;
    if (!plain) {
        if (!(data = member(interp, chunk, "data")))
            return std::nullopt;
        interp.root(*data);
        if (!(position = member(interp, chunk, "position")))
            return std::nullopt;
        if (!position->is_nullish()) {
            std::optional<std::uint64_t> const number = to_unsigned(interp, *position, false);
            if (!number)
                return std::nullopt;
            at = *number;
        }
        if (!(size = member(interp, chunk, "size")))
            return std::nullopt;
        if (!size->is_nullish()) {
            std::optional<std::uint64_t> const number = to_unsigned(interp, *size, false);
            if (!number)
                return std::nullopt;
            length = *number;
        }
        std::optional<js::Value> const type = member(interp, chunk, "type");
        if (!type)
            return std::nullopt;
        if (type->is_undefined())
            return interp.throw_type_error("Failed to read the 'type' property from 'WriteParams': Required member is undefined.");
        std::optional<std::string> const word = usv_string(interp, *type);
        if (!word)
            return std::nullopt;
        if (*word != "write" && *word != "seek" && *word != "truncate")
            return interp.throw_type_error("The provided value '" + *word + "' is not a valid enum value of type WriteCommandType.");
        command = *word;
    }
    fs::Outcome outcome = fs::Outcome::Done;
    if (command == "write") {
        if (data->is_undefined())
            return plain ? interp.throw_type_error("The provided value is not of type 'WriteParams'.") : refused("write requires a data argument");
        if (data->is_null())
            return interp.throw_type_error("Invalid params passed. write requires a non-null data");
        std::optional<std::vector<std::uint8_t>> const bytes = data_bytes(interp, *data);
        if (!bytes)
            return std::nullopt;
        if (position->is_nullish())
            at = writing.cursor;
        outcome = writing.file->write(at, *bytes);
        if (outcome == fs::Outcome::Done)
            writing.cursor = at + bytes->size();
    } else if (command == "seek") {
        if (position->is_undefined())
            return refused("seek requires a position argument");
        if (position->is_null())
            return interp.throw_type_error("Invalid params passed. seek requires a non-null position");
        writing.cursor = at;
    } else {
        if (size->is_undefined())
            return refused("truncate requires a size argument");
        if (size->is_null())
            return interp.throw_type_error("Invalid params passed. truncate requires a non-null size");
        outcome = writing.file->truncate(length);
        writing.cursor = std::min(writing.cursor, length);
    }
    return outcome == fs::Outcome::Done ? Native(js::Value::undefined()) : throw_outcome(in, outcome);
}

Native create_writable(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    FileSystemHandleObject const* const handle = handle_of(this_value);
    if (handle == nullptr || handle->kind != fs::Kind::File)
        return interp.throw_type_error("Illegal invocation");
    std::optional<bool> const keep = flag(interp, js::argument(args, 0), "keepExistingData");
    if (!keep)
        return std::nullopt;
    Realm::Internals& in = internals_of(interp);
    js::Object* const prototype = in.prototype("FileSystemWritableFileStream");
    if (prototype == nullptr)
        return interp.throw_type_error("Streams are not available");
    auto const writing = std::make_shared<Writing>();
    writing->file = open_file(in, *handle, false, *keep);
    if (!writing->file)
        return std::nullopt;
    js::Value const write = interp.root(js::Value::object(interp.new_native("", 1, [writing](js::Interpreter& inner, js::Value const&, Args given) -> Native {
        js::Interpreter::Roots const roots(inner);
        Native const written = write_chunk(inner, *writing, inner.root(js::argument(given, 0)));
        // A stream that failed is over, and the file is anyone's again.
        if (!written)
            writing->file->abandon();
        return settled(inner, written);
    })));
    js::Value const close = interp.root(js::Value::object(interp.new_native("", 0, [writing](js::Interpreter& inner, js::Value const&, Args) -> Native {
        js::Interpreter::Roots const roots(inner);
        fs::Outcome const outcome = writing->file->commit();
        return settled(inner, outcome == fs::Outcome::Done ? Native(js::Value::undefined()) : throw_outcome(internals_of(inner), outcome));
    })));
    js::Value const abort = interp.root(js::Value::object(interp.new_native("", 1, [writing](js::Interpreter& inner, js::Value const&, Args) -> Native {
        writing->file->abandon();
        return resolved_promise(inner, js::Value::undefined());
    })));
    js::Value const parts[] = { js::Value::object(prototype), write, close, abort };
    return call_streams_hook(in, "fileStream", parts);
}

// write(), seek() and truncate() of the stream itself: one chunk through a
// writer of its own.
Native write_once(js::Interpreter& interp, js::Value const& stream, js::Value const& chunk)
{
    js::Value const parts[] = { stream, chunk };
    return call_streams_hook(internals_of(interp), "writeOnce", parts);
}

Native write_command(js::Interpreter& interp, js::Value const& stream, std::string_view type, std::string_view name, js::Value const& given)
{
    std::optional<std::uint64_t> const number = to_unsigned(interp, given, false);
    if (!number)
        return std::nullopt;
    js::Object* const chunk = interp.new_object();
    interp.root(js::Value::object(chunk));
    chunk->put(interp.key("type"), interp.root(js::Value::string(interp.string(type))), js::default_attributes);
    chunk->put(interp.key(name), js::Value::number(static_cast<double>(*number)), js::default_attributes);
    return write_once(interp, stream, js::Value::object(chunk));
}

// --- A dedicated worker's access handle ----------------------------------------------------------

SyncAccessHandleObject* access_of(js::Interpreter& interp, js::Value const& value)
{
    auto* const handle = value.is_object() ? dynamic_cast<SyncAccessHandleObject*>(value.as_object()) : nullptr;
    if (handle == nullptr)
        (void)interp.throw_type_error("Illegal invocation");
    else if (handle->file->over())
        (void)internals_of(interp).throw_dom_exception("InvalidStateError", "The access handle was already closed");
    else
        return handle;
    return nullptr;
}

template<bool writes>
Native transfer(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    SyncAccessHandleObject* const handle = access_of(interp, this_value);
    if (handle == nullptr)
        return std::nullopt;
    if (!buffer_source_bytes_allow_shared(js::argument(args, 0)))
        return interp.throw_type_error("The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
    std::optional<js::Value> const given = member(interp, js::argument(args, 1), "at");
    if (!given)
        return std::nullopt;
    std::uint64_t at = handle->cursor;
    if (!given->is_undefined()) {
        std::optional<std::uint64_t> const number = to_unsigned(interp, *given, true);
        if (!number)
            return std::nullopt;
        at = *number;
    }
    // (Looked at only now: reading the options may have run a script.)
    std::span<std::uint8_t const> const bytes = *buffer_source_bytes_allow_shared(args[0]);
    std::size_t count = bytes.size();
    if constexpr (writes) {
        fs::Outcome const outcome = handle->file->write(at, bytes);
        if (outcome != fs::Outcome::Done)
            return throw_outcome(internals_of(interp), outcome);
    } else {
        count = handle->file->read(at, std::span<std::uint8_t>(const_cast<std::uint8_t*>(bytes.data()), bytes.size()));
    }
    handle->cursor = at + count;
    return js::Value::number(static_cast<double>(count));
}

Native create_access_handle(js::Interpreter& interp, js::Value const& this_value, Args)
{
    FileSystemHandleObject const* const handle = handle_of(this_value);
    if (handle == nullptr || handle->kind != fs::Kind::File)
        return interp.throw_type_error("Illegal invocation");
    Realm::Internals& in = internals_of(interp);
    std::shared_ptr<fs::Storage::Open> file = open_file(in, *handle, true, true);
    if (!file)
        return std::nullopt;
    return js::Value::object(interp.heap().allocate<SyncAccessHandleObject>(in.prototype(access_handle_name), std::move(file)));
}

void define_access_handle(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object& access = *define_interface(in, access_handle_name, nullptr);
    define_operation(interpreter, access, "read", 1, transfer<false>);
    define_operation(interpreter, access, "write", 1, transfer<true>);
    define_operation(interpreter, access, "truncate", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        SyncAccessHandleObject* const handle = access_of(interp, this_value);
        if (handle == nullptr)
            return std::nullopt;
        std::optional<std::uint64_t> const size = to_unsigned(interp, js::argument(args, 0), true);
        if (!size)
            return std::nullopt;
        fs::Outcome const outcome = handle->file->truncate(*size);
        if (outcome != fs::Outcome::Done)
            return throw_outcome(internals_of(interp), outcome);
        handle->cursor = std::min(handle->cursor, *size);
        return js::Value::undefined();
    });
    define_operation(interpreter, access, "getSize", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        SyncAccessHandleObject* const handle = access_of(interp, this_value);
        return handle != nullptr ? Native(js::Value::number(static_cast<double>(handle->file->size()))) : std::nullopt;
    });
    define_operation(interpreter, access, "flush", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        SyncAccessHandleObject* const handle = access_of(interp, this_value);
        if (handle == nullptr)
            return std::nullopt;
        handle->file->flush();
        return js::Value::undefined();
    });
    define_operation(interpreter, access, "close", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* const handle = this_value.is_object() ? dynamic_cast<SyncAccessHandleObject*>(this_value.as_object()) : nullptr;
        if (handle == nullptr)
            return interp.throw_type_error("Illegal invocation");
        handle->file->abandon(); // (what was written in place stays)
        return js::Value::undefined();
    });
}

// --- The interfaces --------------------------------------------------------------------------------

// An operation answering with a promise of what `answer` gives.
template<auto answer>
Native promised(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    js::Interpreter::Roots const roots(interp);
    return settled(interp, answer(interp, this_value, args));
}

void define_interfaces(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object& handle = *define_interface(in, "FileSystemHandle", nullptr);
    define_getter(in, handle, "kind", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        FileSystemHandleObject const* const found = handle_of(this_value);
        if (found == nullptr)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::string(interp.string(std::string_view(found->kind == fs::Kind::File ? "file" : "directory")));
    });
    define_getter(in, handle, "name", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        FileSystemHandleObject const* const found = handle_of(this_value);
        if (found == nullptr)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::string(interp.string(std::string_view(found->name())));
    });
    static constexpr auto is_same = [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        FileSystemHandleObject const* const one = handle_of(this_value);
        FileSystemHandleObject const* const other = handle_of(js::argument(args, 0));
        if (one == nullptr || other == nullptr)
            return interp.throw_type_error("parameter 1 is not of type 'FileSystemHandle'.");
        // (Both are of this realm's origin: a handle is made in no other.)
        return js::Value::boolean(one->kind == other->kind && one->path == other->path);
    };
    define_promise_operation(interpreter, handle, "isSameEntry", 1, promised<is_same>);

    js::Object& file = *define_interface(in, "FileSystemFileHandle", &handle);
    define_promise_operation(interpreter, file, "getFile", 0, promised<get_file>);
    define_promise_operation(interpreter, file, "createWritable", 0, promised<create_writable>);
    if (in_dedicated_worker(in)) {
        define_promise_operation(interpreter, file, "createSyncAccessHandle", 0, promised<create_access_handle>);
        define_access_handle(in);
    }

    using Gives = DirectoryIteratorObject::Gives;
    static constexpr auto get_file_handle = [](js::Interpreter& interp, js::Value const& this_value, Args args) { return get_entry(interp, this_value, args, fs::Kind::File); };
    static constexpr auto get_directory_handle = [](js::Interpreter& interp, js::Value const& this_value, Args args) { return get_entry(interp, this_value, args, fs::Kind::Directory); };
    js::Object& folder = *define_interface(in, "FileSystemDirectoryHandle", &handle);
    define_promise_operation(interpreter, folder, "getFileHandle", 1, promised<get_file_handle>);
    define_promise_operation(interpreter, folder, "getDirectoryHandle", 1, promised<get_directory_handle>);
    define_promise_operation(interpreter, folder, "removeEntry", 1, promised<remove_entry>);
    define_promise_operation(interpreter, folder, "resolve", 1, promised<resolve_entry>);
    js::NativeFunction* const entries = define_operation(interpreter, folder, "entries", 0, iterate<Gives::Entries>);
    define_operation(interpreter, folder, "keys", 0, iterate<Gives::Keys>);
    define_operation(interpreter, folder, "values", 0, iterate<Gives::Values>);
    folder.put(js::PropertyKey::symbol(interpreter.atoms().symbol_async_iterator), js::Value::object(entries), js::builtin_attributes);

    js::Object* const iterator = interpreter.new_object(interpreter.intrinsics().async_iterator_prototype);
    define_promise_operation(interpreter, *iterator, "next", 0, promised<next_entry>);
    define_promise_operation(interpreter, *iterator, "return", 1, promised<end_iteration>, false);
    iterator->put(js::PropertyKey::symbol(interpreter.atoms().symbol_to_string_tag), in.string(iterator_name), js::Configurable);
    in.same_objects[std::string(iterator_name)] = iterator;
}

void define_stream(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    std::optional<js::Value> const parent = call_streams_hook(in, "writablePrototype", {});
    if (!parent || !parent->is_object()) {
        interpreter.clear_exception();
        return;
    }
    js::Object& stream = *define_interface(in, "FileSystemWritableFileStream", parent->as_object());
    static constexpr auto write = [](js::Interpreter& interp, js::Value const& this_value, Args args) { return write_once(interp, this_value, js::argument(args, 0)); };
    static constexpr auto seek = [](js::Interpreter& interp, js::Value const& this_value, Args args) { return write_command(interp, this_value, "seek", "position", js::argument(args, 0)); };
    static constexpr auto truncate = [](js::Interpreter& interp, js::Value const& this_value, Args args) { return write_command(interp, this_value, "truncate", "size", js::argument(args, 0)); };
    define_promise_operation(interpreter, stream, "write", 1, promised<write>);
    define_promise_operation(interpreter, stream, "seek", 1, promised<seek>);
    define_promise_operation(interpreter, stream, "truncate", 1, promised<truncate>);
}

// The interfaces made, all at once; what a page has put over one of their
// names stays.
void load_file_system(Realm::Internals& in)
{
    if (in.file_system_loaded)
        return;
    in.file_system_loaded = true;
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::RealmScope const inside(interpreter, in.realm_record);
    js::Interpreter::Roots const roots(interpreter);
    js::Object& global = *interpreter.global();
    std::vector<std::pair<js::PropertyKey, js::Value>> theirs;
    auto const note = [&](std::string_view name) {
        js::PropertyKey const key = interpreter.key(name);
        js::PropertyRef const now = global.peek_own(key);
        // (The one being looked at stands undefined meanwhile.)
        if (now != nullptr && now->lazy == js::Property::NotLazy && !now->accessor && !now->value.is_undefined())
            theirs.emplace_back(key, interpreter.root(now->value));
    };
    for (std::string_view const name : interface_names)
        note(name);
    note(access_handle_name);
    define_interfaces(in);
    define_stream(in);
    for (auto const& [key, value] : theirs)
        global.put(key, value, js::builtin_attributes);
}

js::Value first_look(js::Object& global, js::PropertyKey const& key, js::RealmRecord& realm)
{
    auto* const host = static_cast<Realm*>(realm.host_defined);
    if (host == nullptr || host->internals().realm_record != &realm)
        return js::Value::undefined();
    load_file_system(host->internals());
    js::PropertyRef const now = global.peek_own(key);
    return now != nullptr && now->lazy == js::Property::NotLazy && !now->accessor ? now->value : js::Value::undefined();
}

}

std::shared_ptr<fs::Storage> file_storage(Realm::Internals& in)
{
    std::string const origin = storage_origin(in);
    if (origin.empty())
        return nullptr;
    std::string const place = origin + storage_within(in);
    if (in.hooks.file_storage) {
        if (std::shared_ptr<fs::Storage> storage = in.hooks.file_storage(place))
            return storage;
    }
    std::shared_ptr<fs::Storage>& kept = in.agent.file_storages[place];
    if (!kept)
        kept = std::make_shared<fs::KeptStorage>(std::filesystem::path());
    return kept;
}

Native origin_directory(Realm::Internals& in)
{
    js::Interpreter::Roots const roots(in.interpreter);
    std::shared_ptr<fs::Storage> storage = secure_context(in) ? file_storage(in) : nullptr;
    if (!storage)
        return settled(in.interpreter, in.throw_dom_exception("SecurityError", "Storage directory access is denied."));
    return settled(in.interpreter, make_handle(in, std::move(storage), {}, fs::Kind::Directory));
}

std::optional<FileSystemHandleCopy> file_system_handle_copy(Realm::Internals& in, js::Object const& object)
{
    auto const* const handle = dynamic_cast<FileSystemHandleObject const*>(&object);
    if (handle == nullptr)
        return std::nullopt;
    FileSystemHandleCopy copy;
    copy.origin = storage_origin(in);
    for (std::string const& name : handle->path)
        copy.path += "/" + name;
    copy.file = handle->kind == fs::Kind::File;
    return copy;
}

std::optional<js::Value> file_system_handle_from_copy(Realm::Internals& in, FileSystemHandleCopy const& copy)
{
    // Of its own origin only.
    std::shared_ptr<fs::Storage> storage = !copy.origin.empty() && copy.origin == storage_origin(in) && secure_context(in) ? file_storage(in) : nullptr;
    if (!storage)
        return std::nullopt;
    fs::Path path;
    for (std::size_t at = 0; at < copy.path.size();) {
        std::size_t const end = std::min(copy.path.find('/', at + 1), copy.path.size());
        path.push_back(copy.path.substr(at + 1, end - at - 1));
        at = end;
    }
    return make_handle(in, std::move(storage), std::move(path), copy.file ? fs::Kind::File : fs::Kind::Directory);
}

void close_files(Realm::Internals& in)
{
    for (std::weak_ptr<fs::Storage::Open> const& one : in.open_files) {
        if (std::shared_ptr<fs::Storage::Open> const file = one.lock())
            file->abandon();
    }
    in.open_files.clear();
}

void install_file_system(Realm::Internals& in)
{
    if (!secure_context(in))
        return;
    if (!js::lazy_natives()) {
        load_file_system(in);
        return;
    }
    js::Interpreter& interpreter = in.interpreter;
    js::Object& global = *interpreter.global();
    js::RealmRecord& realm = *interpreter.current_realm();
    for (std::string_view const name : interface_names)
        global.put_lazy_value(interpreter.key(name), first_look, realm, js::builtin_attributes);
    if (in_dedicated_worker(in))
        global.put_lazy_value(interpreter.key(access_handle_name), first_look, realm, js::builtin_attributes);
}

}
