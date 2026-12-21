#include "gpu/gl/Context.h"

#include "gpu/gl/Internal.h"

#include <algorithm>

// WebGL 2's queries, sync objects and transform feedback objects. A
// query's result and a sync's signal are shown to the page only in a later
// turn of its loop than the one they were asked in, as WebGL requires.

namespace sashfold::gpu::gl {

using namespace vk;

std::shared_ptr<Query> Context::create_query()
{
    auto query = std::make_shared<Query>();
    query->context = m_id;
    return query;
}

std::shared_ptr<TransformFeedback> Context::create_transform_feedback()
{
    auto feedback = std::make_shared<TransformFeedback>();
    feedback->context = m_id;
    return feedback;
}

std::shared_ptr<Query>* Context::query_slot(GLenum target)
{
    switch (target) {
    case GL_ANY_SAMPLES_PASSED:
    case GL_ANY_SAMPLES_PASSED_CONSERVATIVE:
        return &m_query_samples;
    case GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN:
        return &m_query_feedback;
    default:
        return nullptr;
    }
}

void Context::query_pass_begin()
{
    Query* const query = m_query_samples.get();
    if (!query || !query->pool || query->in_pass)
        return;
    if (query->slots >= Query::slot_count) {
        query->overflowed = true;
        return;
    }
    m_gpu->vk().cmd_begin_query(m_commands, query->pool, query->slots, 0);
    query->in_pass = true;
}

void Context::query_pass_end()
{
    Query* const query = m_query_samples.get();
    if (!query || !query->in_pass)
        return;
    m_gpu->vk().cmd_end_query(m_commands, query->pool, query->slots);
    ++query->slots;
    query->in_pass = false;
}

void Context::begin_query(GLenum target, std::shared_ptr<Query> query)
{
    std::shared_ptr<Query>* const slot = query_slot(target);
    if (!slot)
        return error(GL_INVALID_ENUM, "beginQuery: not a query target");
    if (!usable(query.get(), false, "beginQuery"))
        return;
    if (*slot)
        return error(GL_INVALID_OPERATION, "beginQuery: a query of this kind is running");
    if (query->active || (query->target != 0 && query->target != target))
        return error(GL_INVALID_OPERATION, "beginQuery: the query is running, or was another kind of query");
    query->target = target;
    query->active = true;
    query->ended = false;
    query->resolved = false;
    query->result = 0;
    query->overflowed = false;
    query->slots = 0;
    query->in_pass = false;
    std::erase(m_pending_queries, query);
    if (slot == &m_query_samples) {
        end_pass();
        if (!query->pool) {
            VkQueryPoolCreateInfo const info { st::query_pool_create_info, nullptr, 0, query_type_occlusion, Query::slot_count, 0 };
            if (VkResult const r = m_gpu->vk().create_query_pool(m_gpu->device(), &info, nullptr, &query->pool); r != success) {
                m_gpu->note(r);
                query->pool = 0;
            }
            query->gpu = m_gpu;
        }
        if (query->pool)
            m_gpu->vk().cmd_reset_query_pool(commands(), query->pool, 0, Query::slot_count);
    }
    *slot = std::move(query);
}

void Context::end_query(GLenum target)
{
    std::shared_ptr<Query>* const slot = query_slot(target);
    if (!slot)
        return error(GL_INVALID_ENUM, "endQuery: not a query target");
    if (!*slot || (*slot)->target != target)
        return error(GL_INVALID_OPERATION, "endQuery: no query of this kind is running");
    std::shared_ptr<Query> query = std::move(*slot);
    if (slot == &m_query_samples && query->in_pass) {
        // The pass is closed with the query still in its slot, so that its
        // last count is ended.
        *slot = query;
        end_pass();
        slot->reset();
    } else {
        slot->reset();
    }
    query->active = false;
    query->ended = true;
    query->ended_at = m_turn;
    query->ended_round = m_submits;
    if (target == GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN || !query->pool)
        query->resolved = true;
    else
        m_pending_queries.push_back(std::move(query));
}

void Context::settle_queries()
{
    for (std::shared_ptr<Query> const& query : m_pending_queries) {
        if (query->resolved || m_submits <= query->ended_round)
            continue;
        std::uint64_t counts[Query::slot_count] = {};
        bool any = query->overflowed;
        if (query->slots != 0 && !lost()) {
            VkResult const r = m_gpu->vk().get_query_pool_results(m_gpu->device(), query->pool, 0, query->slots, sizeof(std::uint64_t) * query->slots,
                counts, sizeof(std::uint64_t), query_result_64 | query_result_wait);
            m_gpu->note(r);
            for (std::uint32_t i = 0; i < query->slots; ++i)
                any = any || counts[i] != 0;
        }
        query->result = any ? 1 : 0;
        query->resolved = true;
    }
    std::erase_if(m_pending_queries, [](std::shared_ptr<Query> const& query) { return query->resolved; });
}

Param Context::get_query(GLenum target, GLenum name)
{
    std::shared_ptr<Query>* const slot = query_slot(target);
    if (!slot || name != GL_CURRENT_QUERY) {
        error(GL_INVALID_ENUM, "getQuery: not a query target or parameter");
        return Param::null();
    }
    if (*slot && (*slot)->target == target)
        return Param::of_object(*slot);
    return Param::null();
}

Param Context::get_query_parameter(Query& query, GLenum name)
{
    if (name != GL_QUERY_RESULT && name != GL_QUERY_RESULT_AVAILABLE) {
        error(GL_INVALID_ENUM, "getQueryParameter: not a query parameter");
        return Param::null();
    }
    if (query.active || !query.ended) {
        error(GL_INVALID_OPERATION, "getQueryParameter: the query is running or was never run");
        return Param::null();
    }
    // The result is there to be seen from the turn after the query ended.
    bool const later = m_turn > query.ended_at;
    if (later && !query.resolved)
        submit();
    bool const available = later && query.resolved;
    if (name == GL_QUERY_RESULT_AVAILABLE)
        return Param::of_bool(available);
    if (!available) {
        error(GL_INVALID_OPERATION, "getQueryParameter: the result is not available yet");
        return Param::null();
    }
    return Param::of_uint(query.result);
}

void Context::delete_query(std::shared_ptr<Query> const& query)
{
    if (!query || query->context != m_id || query->deleted)
        return;
    query->deleted = true;
    if (m_query_samples == query) {
        if (query->in_pass)
            end_pass();
        m_query_samples.reset();
    }
    if (m_query_feedback == query)
        m_query_feedback.reset();
    query->active = false;
    std::erase(m_pending_queries, query);
    // Its pool may be in commands not yet sent.
    keep_other(query);
}

// --- Sync objects ---------------------------------------------------------------------

std::shared_ptr<Sync> Context::fence_sync(GLenum condition, std::uint32_t flags)
{
    if (condition != GL_SYNC_GPU_COMMANDS_COMPLETE) {
        error(GL_INVALID_ENUM, "fenceSync: not a condition");
        return nullptr;
    }
    if (flags != 0) {
        error(GL_INVALID_VALUE, "fenceSync: the flags are not 0");
        return nullptr;
    }
    auto sync = std::make_shared<Sync>();
    sync->context = m_id;
    sync->made_at = m_turn;
    sync->flushed_at = m_submits;
    return sync;
}

GLenum Context::client_wait_sync(Sync& sync, std::uint32_t flags, std::uint64_t timeout)
{
    if ((flags & ~GL_SYNC_FLUSH_COMMANDS_BIT) != 0) {
        error(GL_INVALID_VALUE, "clientWaitSync: not a flag");
        return GL_WAIT_FAILED;
    }
    if (timeout > 0) {
        error(GL_INVALID_OPERATION, "clientWaitSync: the timeout is longer than MAX_CLIENT_WAIT_TIMEOUT_WEBGL");
        return GL_WAIT_FAILED;
    }
    if (sync.signaled)
        return GL_ALREADY_SIGNALED;
    // What came before the sync is done once a round of commands has been
    // sent since; the page sees it from the next turn of its loop.
    if (m_turn > sync.made_at) {
        if (m_submits <= sync.flushed_at)
            submit();
        sync.signaled = true;
        return GL_CONDITION_SATISFIED;
    }
    return GL_TIMEOUT_EXPIRED;
}

Param Context::get_sync_parameter(Sync& sync, GLenum name)
{
    switch (name) {
    case GL_OBJECT_TYPE:
        return Param::of_uint(GL_SYNC_FENCE);
    case GL_SYNC_STATUS:
        if (!sync.signaled && m_turn > sync.made_at) {
            if (m_submits <= sync.flushed_at)
                submit();
            sync.signaled = true;
        }
        return Param::of_uint(sync.signaled ? GL_SIGNALED : GL_UNSIGNALED);
    case GL_SYNC_CONDITION:
        return Param::of_uint(GL_SYNC_GPU_COMMANDS_COMPLETE);
    case GL_SYNC_FLAGS:
        return Param::of_uint(0);
    default:
        error(GL_INVALID_ENUM, "getSyncParameter: not a sync parameter");
        return Param::null();
    }
}

void Context::delete_sync(std::shared_ptr<Sync> const& sync)
{
    if (sync && sync->context == m_id)
        sync->deleted = true;
}

// --- Transform feedback ---------------------------------------------------------------

void Context::bind_transform_feedback(GLenum target, std::shared_ptr<TransformFeedback> feedback)
{
    if (target != GL_TRANSFORM_FEEDBACK)
        return error(GL_INVALID_ENUM, "bindTransformFeedback: not TRANSFORM_FEEDBACK");
    if (!usable(feedback.get(), true, "bindTransformFeedback"))
        return;
    if (m_feedback->active && !m_feedback->paused)
        return error(GL_INVALID_OPERATION, "bindTransformFeedback: transform feedback is active");
    if (feedback)
        feedback->bound_once = true;
    m_feedback = feedback ? std::move(feedback) : m_default_feedback;
}

void Context::delete_transform_feedback(std::shared_ptr<TransformFeedback> const& feedback)
{
    if (!feedback || feedback->context != m_id || feedback->deleted)
        return;
    if (feedback->active)
        return error(GL_INVALID_OPERATION, "deleteTransformFeedback: transform feedback is active");
    feedback->deleted = true;
    if (m_feedback == feedback)
        m_feedback = m_default_feedback;
}

void Context::begin_transform_feedback(GLenum primitive)
{
    if (primitive != GL_POINTS && primitive != GL_LINES && primitive != GL_TRIANGLES)
        return error(GL_INVALID_ENUM, "beginTransformFeedback: not a primitive transform feedback records");
    TransformFeedback& feedback = *m_feedback;
    if (feedback.active)
        return error(GL_INVALID_OPERATION, "beginTransformFeedback: transform feedback is active already");
    if (!m_program || m_program->info.feedback.empty())
        return error(GL_INVALID_OPERATION, "beginTransformFeedback: the program in use records no varyings");
    std::vector<int> const& strides = m_program->info.feedback_strides;
    std::uint64_t capacity = ~std::uint64_t { 0 };
    for (std::size_t i = 0; i < strides.size() && i < feedback.buffers.size(); ++i) {
        IndexedBuffer const& point = feedback.buffers[i];
        if (!point.buffer)
            return error(GL_INVALID_OPERATION, "beginTransformFeedback: a buffer the program records into is not bound");
        for (std::size_t other = 0; other < i; ++other) {
            if (feedback.buffers[other].buffer == point.buffer)
                return error(GL_INVALID_OPERATION, "beginTransformFeedback: one buffer is bound to two binding points");
        }
        std::int64_t const size = point.size != 0 ? point.size : static_cast<std::int64_t>(point.buffer->data.size()) - point.offset;
        std::int64_t const within = std::min(size, static_cast<std::int64_t>(point.buffer->data.size()) - point.offset);
        std::uint64_t const room_for = within <= 0 || strides[i] <= 0 ? 0 : static_cast<std::uint64_t>(within) / static_cast<std::uint64_t>(strides[i]);
        capacity = std::min(capacity, room_for);
    }
    feedback.active = true;
    feedback.paused = false;
    feedback.primitive = primitive;
    feedback.program = m_program;
    feedback.written = {};
    feedback.vertices = 0;
    feedback.capacity = capacity;
}

void Context::end_transform_feedback()
{
    TransformFeedback& feedback = *m_feedback;
    if (!feedback.active)
        return error(GL_INVALID_OPERATION, "endTransformFeedback: transform feedback is not active");
    feedback.active = false;
    feedback.paused = false;
    feedback.program.reset();
}

void Context::pause_transform_feedback()
{
    TransformFeedback& feedback = *m_feedback;
    if (!feedback.active || feedback.paused)
        return error(GL_INVALID_OPERATION, "pauseTransformFeedback: transform feedback is not active, or is paused");
    feedback.paused = true;
}

void Context::resume_transform_feedback()
{
    TransformFeedback& feedback = *m_feedback;
    if (!feedback.active || !feedback.paused)
        return error(GL_INVALID_OPERATION, "resumeTransformFeedback: transform feedback is not paused");
    if (feedback.program != m_program)
        return error(GL_INVALID_OPERATION, "resumeTransformFeedback: the program in use is not the one it was begun with");
    feedback.paused = false;
}

}
