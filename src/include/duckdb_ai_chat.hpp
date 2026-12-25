#pragma once

#include "duckdb.hpp"
#include "duckdb_ai_provider.hpp"

#include <functional>
#include <memory>

namespace duckdb {
class ExtensionLoader;

namespace duckdb_ai {

//! Fails at bind unless the type can hold a conversation: a list of structs with role and content, or JSON text.
void CheckConversationType(const LogicalType &type, const string &function_name);

//! Reads a conversation into the options and returns its text for token estimates and logs. Turns without content are
//! left out. System turns are accepted only at the start, where they extend the system prompt.
string ApplyConversation(const Value &conversation, CompletionOptions &options);

//! Implemented next to the option, secret and worker handling in duckdb_ai_extension.cpp.
CompletionOptions ChatStreamOptions(ClientContext &context, const named_argument_map_t &parameters,
                                    const string &function_name);
void ResolveChatSecret(ClientContext &context, CompletionOptions &options);
//! Runs the task on a long-lived thread that no other stream uses, so provider connections are reused.
void RunChatStream(ClientContext &context, const std::function<void()> &task);

//! ai_chat_stream and ai_chat_start without their call options, which duckdb_ai_extension.cpp adds from the shared
//! option list.
TableFunction ChatStreamFunction();
TableFunction ChatStartFunction();

//! Adds ai_chat_read and ai_chat_cancel.
void RegisterChatReaders(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
