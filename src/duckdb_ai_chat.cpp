// Conversations for ai_chat and ai_chat_stream. ai_chat runs like every other row function in duckdb_ai_extension.cpp.
// ai_chat_stream returns the answer as rows while the provider writes it: the request runs on its own thread, and the
// scan gives its thread back to DuckDB while it waits, which is what lets a client fetch the first rows early.

#include "duckdb_ai_chat.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parallel/interrupt.hpp"
#include "duckdb_ai_yyjson.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace duckdb {
namespace duckdb_ai {

namespace {

const char *const CONVERSATION_HINT = "for example list({role: role, content: content} ORDER BY turn)";

string TextOrEmpty(const Value &value) {
	if (value.IsNull()) {
		return string();
	}
	return value.type().id() == LogicalTypeId::VARCHAR ? StringValue::Get(value) : value.ToString();
}

vector<ChatMessage> MessagesFromJson(const string &input, const string &function_name) {
	std::string error;
	auto doc = ReadYyjsonDocument(input, error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	if (!root || !duckdb_yyjson::yyjson_is_arr(root)) {
		throw InvalidInputException("%s expects a list of messages, %s, or the same as a JSON array. For a single "
		                            "prompt use ai_complete.",
		                            function_name, CONVERSATION_HINT);
	}
	vector<ChatMessage> messages;
	duckdb_yyjson::yyjson_val *entry;
	size_t index;
	size_t max;
	yyjson_arr_foreach(root, index, max, entry) {
		ChatMessage message;
		auto content = YyjsonObjectGet(entry, "content");
		if (!YyjsonDirectString(entry, "role", message.role) ||
		    (content && !duckdb_yyjson::yyjson_is_null(content) &&
		     !YyjsonDirectString(entry, "content", message.content))) {
			throw InvalidInputException("%s message %llu must be a JSON object with a text role and a text content. "
			                            "Use ai_provider_call for images and tool calls.",
			                            function_name, static_cast<unsigned long long>(index + 1));
		}
		messages.push_back(std::move(message));
	}
	return messages;
}

vector<ChatMessage> MessagesFromList(const Value &conversation) {
	vector<ChatMessage> messages;
	auto &entries = conversation.type().id() == LogicalTypeId::ARRAY ? ArrayValue::GetChildren(conversation)
	                                                                 : ListValue::GetChildren(conversation);
	for (auto &entry : entries) {
		if (entry.IsNull()) {
			continue;
		}
		ChatMessage message;
		auto &fields = StructType::GetChildTypes(entry.type());
		auto &values = StructValue::GetChildren(entry);
		for (idx_t i = 0; i < fields.size(); i++) {
			auto name = StringUtil::Lower(fields[i].first.GetIdentifierName());
			if (name == "role") {
				message.role = TextOrEmpty(values[i]);
			} else if (name == "content") {
				message.content = TextOrEmpty(values[i]);
			}
		}
		messages.push_back(std::move(message));
	}
	return messages;
}

//! What the request thread and the scan share.
struct ChatStream {
	struct Piece {
		string text;
		string error;
		ModelIdentity model;
	};

	void Push(Piece piece) {
		Update([&]() { pieces.push_back(std::move(piece)); });
	}

	void Finish(const std::exception_ptr &failure_p) {
		Update([&]() {
			failure = failure_p;
			finished = true;
		});
	}

	template <class CHANGE>
	void Update(CHANGE change) {
		InterruptState parked;
		{
			std::lock_guard<std::mutex> guard(stream_lock);
			change();
			std::swap(parked, waiting);
		}
		changed.notify_all();
		if (parked.CanCallback()) {
			parked.Callback();
		}
	}

	std::mutex stream_lock;
	std::condition_variable changed;
	std::deque<Piece> pieces;
	bool finished = false;
	std::exception_ptr failure;
	//! The scan, when it gave its thread back to wait for the next piece.
	InterruptState waiting;
	std::atomic<bool> cancelled {false};
};

struct ChatStreamBindData : public FunctionData {
	Value conversation;
	CompletionOptions options;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ChatStreamBindData>(*this);
	}
	bool Equals(const FunctionData &other) const override {
		return this == &other;
	}
	bool SupportStatementCache() const override {
		// Settings can change between executions.
		return false;
	}
};

struct ChatStreamState : public GlobalTableFunctionState {
	~ChatStreamState() override {
		if (!stream) {
			return;
		}
		// The request uses the client context, so it must end before the query does.
		stream->cancelled = true;
		std::unique_lock<std::mutex> guard(stream->stream_lock);
		stream->changed.wait(guard, [&]() { return stream->finished; });
	}

	std::shared_ptr<ChatStream> stream;
	int64_t next_index = 0;
};

unique_ptr<FunctionData> ChatStreamBind(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<ChatStreamBindData>();
	result->conversation = input.inputs[0];
	if (!result->conversation.IsNull()) {
		CheckConversationType(result->conversation.type(), "ai_chat_stream");
	}
	result->options = ChatStreamOptions(context, input.named_parameters);
	names = {"delta_index", "delta", "error", "provider", "model"};
	return_types = {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> ChatStreamInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<ChatStreamBindData>();
	auto result = make_uniq<ChatStreamState>();
	if (bind_data.conversation.IsNull()) {
		return std::move(result);
	}
	auto stream = std::make_shared<ChatStream>();
	auto options = bind_data.options;
	AttachProviderRuntimeState(options, context);
	auto model = std::make_shared<ModelIdentity>();
	options.answered_by = model;
	options.on_text = [stream, model](const std::string &text) {
		stream->Push({text, "", *model});
	};
	auto conversation = bind_data.conversation;
	auto resolve = [&]() {
		ResolveChatSecret(context, options);
	};
	std::exception_ptr failure;
	try {
		resolve();
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &) {
		if (options.fail_on_error) {
			throw;
		}
		failure = std::current_exception();
	}
	auto run = [stream, model, options, conversation, failure]() mutable {
		std::exception_ptr error;
		try {
			RequestCancelScope cancel(stream->cancelled);
			if (failure) {
				std::rethrow_exception(failure);
			}
			if (!stream->cancelled) {
				auto text = ApplyConversation(conversation, options);
				Complete(text, options);
			}
		} catch (InterruptException &) {
			error = std::current_exception();
		} catch (std::exception &ex) {
			if (options.fail_on_error) {
				error = std::current_exception();
			} else {
				stream->Push({"", ErrorMessage(ex), *model});
			}
		} catch (...) {
			error = std::current_exception();
		}
		stream->Finish(error);
	};
	RunChatStream(context, run);
	// Only now: the state waits for a request that was started.
	result->stream = std::move(stream);
	return std::move(result);
}

Value TextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

void ChatStreamScan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<ChatStreamState>();
	if (!state.stream) {
		return;
	}
	auto &stream = *state.stream;
	std::unique_lock<std::mutex> guard(stream.stream_lock);
	while (stream.pieces.empty() && !stream.finished) {
		if (data.interrupt_state && data.results_execution_mode == AsyncResultsExecutionMode::TASK_EXECUTOR) {
			// Park until the next piece arrives. DuckDB then returns the rows it already has to the client.
			stream.waiting = *data.interrupt_state;
			data.async_result = SourceResultType::BLOCKED;
			return;
		}
		context.BlockingInterruptCheck();
		stream.changed.wait_for(guard, std::chrono::milliseconds(100));
	}
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE && !stream.pieces.empty()) {
		auto &piece = stream.pieces.front();
		output.data[0].SetValue(count, Value::BIGINT(state.next_index++));
		output.data[1].SetValue(count, TextOrNull(piece.text));
		output.data[2].SetValue(count, TextOrNull(piece.error));
		output.data[3].SetValue(count, TextOrNull(piece.model.provider));
		output.data[4].SetValue(count, TextOrNull(piece.model.model));
		stream.pieces.pop_front();
		count++;
	}
	output.SetChildCardinality(count);
	if (!count && stream.failure) {
		std::rethrow_exception(stream.failure);
	}
}

} // namespace

void CheckConversationType(const LogicalType &type, const string &function_name) {
	auto id = type.id();
	if (id == LogicalTypeId::VARCHAR || id == LogicalTypeId::SQLNULL) {
		return;
	}
	bool role = false;
	bool content = false;
	if (id == LogicalTypeId::LIST || id == LogicalTypeId::ARRAY) {
		auto &child = id == LogicalTypeId::LIST ? ListType::GetChildType(type) : ArrayType::GetChildType(type);
		if (child.id() == LogicalTypeId::SQLNULL) {
			// An empty list. Reading it reports that there is nothing to answer.
			return;
		}
		if (child.id() == LogicalTypeId::STRUCT) {
			for (auto &field : StructType::GetChildTypes(child)) {
				auto name = StringUtil::Lower(field.first.GetIdentifierName());
				role = role || name == "role";
				content = content || name == "content";
			}
		}
	}
	if (!role || !content) {
		throw BinderException("%s expects a list of messages with the fields role and content, %s. Got %s.",
		                      function_name, CONVERSATION_HINT, type.ToString());
	}
}

string ApplyConversation(const Value &conversation, CompletionOptions &options) {
	auto &function_name = options.function_name;
	auto messages = conversation.type().id() == LogicalTypeId::VARCHAR
	                    ? MessagesFromJson(StringValue::Get(conversation), function_name)
	                    : MessagesFromList(conversation);
	auto turns = std::make_shared<std::vector<ChatMessage>>();
	string text;
	for (idx_t i = 0; i < messages.size(); i++) {
		auto &message = messages[i];
		auto role = StringUtil::Lower(message.role);
		if (role != "user" && role != "assistant" && role != "system" && role != "developer") {
			throw InvalidInputException("%s message %llu has the role \"%s\". Use system, user or assistant.",
			                            function_name, static_cast<unsigned long long>(i + 1), message.role);
		}
		if (message.content.find_first_not_of(" \t\r\n") == string::npos) {
			// For example a reply that failed and was saved as NULL. Providers reject empty messages.
			continue;
		}
		if (role == "system" || role == "developer") {
			if (!turns->empty()) {
				// Instructions in the middle are more likely to come from stored user data than from the application.
				throw InvalidInputException("%s message %llu is a system message after the conversation started. Put "
				                            "instructions first or in system_prompt.",
				                            function_name, static_cast<unsigned long long>(i + 1));
			}
			options.system_prompt += (options.system_prompt.empty() ? "" : "\n\n") + message.content;
			continue;
		}
		text += (text.empty() ? "" : "\n") + message.content;
		turns->push_back({role, std::move(message.content)});
	}
	if (turns->empty() || turns->back().role != "user") {
		throw InvalidInputException(
		    "%s needs a user message to answer, but %s. Check the filter and the ORDER BY of "
		    "the conversation.",
		    function_name, turns->empty() ? "the conversation has none" : "the last message is from the assistant");
	}
	options.messages = turns;
	return text;
}

TableFunction ChatStreamFunction() {
	return TableFunction("ai_chat_stream", {LogicalType::ANY}, ChatStreamScan, ChatStreamBind, ChatStreamInit);
}

} // namespace duckdb_ai
} // namespace duckdb
