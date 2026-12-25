// Conversations for ai_chat, ai_chat_stream and ai_chat_start. ai_chat runs like every other row function in
// duckdb_ai_extension.cpp. ai_chat_stream returns the answer as rows while the provider writes it: the request runs on
// its own thread, and the scan gives its thread back to DuckDB while it waits, which is what lets a client fetch the
// first rows early.

#include "duckdb_ai_chat.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/interrupt.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb_ai_background.hpp"
#include "duckdb_ai_function_docs.hpp"
#include "duckdb_ai_tenants.hpp"
#include "duckdb_ai_yyjson.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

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

//! What the request thread and its readers share.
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
		std::vector<InterruptState> parked;
		{
			std::lock_guard<std::mutex> guard(stream_lock);
			change();
			std::swap(parked, waiting);
		}
		changed.notify_all();
		for (auto &reader : parked) {
			reader.Callback();
		}
	}

	//! Waits until the condition holds. Returns false when the scan has to return first: DuckDB then gives the rows it
	//! already has to the client, uses the thread for other work, and scans again after the next update.
	template <class CONDITION>
	bool Wait(ClientContext &context, TableFunctionInput &data, std::unique_lock<std::mutex> &guard,
	          CONDITION condition) {
		while (!condition()) {
			if (data.interrupt_state && data.results_execution_mode == AsyncResultsExecutionMode::TASK_EXECUTOR) {
				waiting.push_back(*data.interrupt_state);
				data.async_result = SourceResultType::BLOCKED;
				return false;
			}
			context.BlockingInterruptCheck();
			changed.wait_for(guard, std::chrono::milliseconds(100));
		}
		return true;
	}

	std::mutex stream_lock;
	std::condition_variable changed;
	std::vector<Piece> pieces;
	bool finished = false;
	std::exception_ptr failure;
	//! Scans that gave their thread back.
	std::vector<InterruptState> waiting;
	std::atomic<bool> cancelled {false};
};

struct ChatRequest : public FunctionData {
	Value conversation;
	CompletionOptions options;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ChatRequest>(*this);
	}
	bool Equals(const FunctionData &other) const override {
		return this == &other;
	}
	bool SupportStatementCache() const override {
		// Settings can change between executions.
		return false;
	}
};

unique_ptr<ChatRequest> BindChatRequest(ClientContext &context, TableFunctionBindInput &input,
                                        const string &function_name) {
	auto result = make_uniq<ChatRequest>();
	result->conversation = input.inputs[0];
	if (!result->conversation.IsNull()) {
		CheckConversationType(result->conversation.type(), function_name);
	}
	result->options = ChatStreamOptions(context, input.named_parameters, function_name);
	return result;
}

//! Sends the request on a thread of its own. The statement resolves the secret. The request uses the context of a
//! connection that stays open until close is called.
void StartChatRequest(ClientContext &statement, ClientContext &context, const ChatRequest &request,
                      const std::shared_ptr<ChatStream> &stream, const std::function<void()> &close) {
	auto options = request.options;
	AttachProviderRuntimeState(options, context);
	auto model = std::make_shared<ModelIdentity>();
	options.answered_by = model;
	options.on_text = [stream, model](const std::string &text) {
		stream->Push({text, "", *model});
	};
	string text;
	std::exception_ptr failure;
	try {
		ResolveChatSecret(statement, options);
		text = ApplyConversation(request.conversation, options);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &) {
		if (options.fail_on_error) {
			throw;
		}
		failure = std::current_exception();
	}
	auto run = [stream, model, options, text, failure, close]() mutable {
		std::exception_ptr error;
		try {
			RequestCancelScope cancel(stream->cancelled);
			if (failure) {
				std::rethrow_exception(failure);
			}
			if (!stream->cancelled) {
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
		options = CompletionOptions();
		if (close) {
			close();
		}
		stream->Finish(error);
	};
	RunChatStream(context, run);
}

Value TextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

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
	idx_t next_index = 0;
};

unique_ptr<FunctionData> ChatStreamBind(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"delta_index", "delta", "error", "provider", "model"};
	return_types = {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	return BindChatRequest(context, input, "ai_chat_stream");
}

unique_ptr<GlobalTableFunctionState> ChatStreamInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &request = input.bind_data->Cast<ChatRequest>();
	auto result = make_uniq<ChatStreamState>();
	if (request.conversation.IsNull()) {
		return std::move(result);
	}
	auto stream = std::make_shared<ChatStream>();
	StartChatRequest(context, context, request, stream, nullptr);
	// Only now: the state waits for a request that was started.
	result->stream = std::move(stream);
	return std::move(result);
}

void ChatStreamScan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<ChatStreamState>();
	if (!state.stream) {
		return;
	}
	auto &stream = *state.stream;
	std::unique_lock<std::mutex> guard(stream.stream_lock);
	if (!stream.Wait(context, data, guard,
	                 [&]() { return stream.finished || stream.pieces.size() > state.next_index; })) {
		return;
	}
	idx_t count = 0;
	for (; count < STANDARD_VECTOR_SIZE && state.next_index < stream.pieces.size(); count++) {
		auto &piece = stream.pieces[state.next_index];
		output.data[0].SetValue(count, Value::BIGINT(NumericCast<int64_t>(state.next_index++)));
		output.data[1].SetValue(count, TextOrNull(piece.text));
		output.data[2].SetValue(count, TextOrNull(piece.error));
		output.data[3].SetValue(count, TextOrNull(piece.model.provider));
		output.data[4].SetValue(count, TextOrNull(piece.model.model));
	}
	output.SetChildCardinality(count);
	if (!count && stream.failure) {
		std::rethrow_exception(stream.failure);
	}
}

// ai_chat_start, ai_chat_read and ai_chat_cancel: the same request, read with one statement after the other. This works
// where the rows of one statement arrive together, for example over Quack.

using Clock = std::chrono::steady_clock;

constexpr idx_t MAX_OPEN_CHATS = 256;
//! ai_chat_read returns without new text after this time, before proxies between client and server give up.
constexpr auto LONGEST_READ = std::chrono::milliseconds(10000);
constexpr auto CHECK_INTERVAL = std::chrono::seconds(1);
//! An answer that nobody reads any more is stopped, because every piece costs money.
constexpr auto STOP_UNREAD_AFTER = std::chrono::seconds(60);
constexpr auto FORGET_AFTER = std::chrono::minutes(10);

//! The ID gives access to the answer, so it must not come from a predictable generator such as that of uuid().
string SecretId() {
	std::random_device random;
	string id;
	for (idx_t i = 0; i < 4; i++) {
		id += StringUtil::Format("%08x", static_cast<uint32_t>(random()));
	}
	return id;
}

class Chat : public BackgroundWork {
public:
	explicit Chat(ClientContext &starter)
	    : id(SecretId()), tenant(LockedTenant(starter)), stream(std::make_shared<ChatStream>()),
	      connection(make_uniq<Connection>(CopySession(starter))) {
	}

	void Start(ClientContext &statement, const ChatRequest &request, const std::shared_ptr<Chat> &self) {
		try {
			StartChatRequest(statement, *connection->context, request, stream, [self]() { self->connection.reset(); });
		} catch (...) {
			// There is no request that would end it, and the database waits for its end when it closes.
			connection.reset();
			stream->Finish(nullptr);
			throw;
		}
	}

	bool IsFinished() override {
		std::lock_guard<std::mutex> guard(stream->stream_lock);
		return stream->finished;
	}

	void Cancel() override {
		std::lock_guard<std::mutex> guard(stream->stream_lock);
		// An answer that already ended keeps its own end.
		if (!stream->finished) {
			stream->cancelled = true;
		}
	}

	void Stop(optional_ptr<ClientContext> waiting) override {
		Cancel();
		std::unique_lock<std::mutex> guard(stream->stream_lock);
		while (!stream->finished) {
			if (waiting) {
				waiting->BlockingInterruptCheck();
			}
			stream->changed.wait_for(guard, std::chrono::milliseconds(100));
		}
	}

	void BeginRead() {
		std::lock_guard<std::mutex> guard(use_lock);
		readers++;
	}

	void EndRead() {
		std::lock_guard<std::mutex> guard(use_lock);
		readers--;
		last_use = Clock::now();
	}

	//! Called at least every CHECK_INTERVAL. Returns false when the chat can be forgotten.
	bool Check() {
		bool finished = IsFinished();
		{
			std::lock_guard<std::mutex> guard(use_lock);
			auto unused = readers ? Clock::duration::zero() : Clock::now() - last_use;
			if (finished) {
				return unused < FORGET_AFTER;
			}
			if (unused >= STOP_UNREAD_AFTER) {
				unread = true;
				Cancel();
			}
		}
		// Readers look at the time when they wake up.
		stream->Update([]() {});
		return true;
	}

	const string id;
	const string tenant;
	const std::shared_ptr<ChatStream> stream;
	//! Whether the request was stopped because nobody read the answer.
	std::atomic<bool> unread {false};

private:
	//! Only the request uses it, and closes it at its end.
	unique_ptr<Connection> connection;

	std::mutex use_lock;
	idx_t readers = 0;
	Clock::time_point last_use = Clock::now();
};

class ChatList : public ObjectCacheEntry {
public:
	~ChatList() override {
		{
			std::lock_guard<std::mutex> guard(mutex);
			closed = true;
		}
		wake.notify_all();
		if (watcher.joinable()) {
			watcher.join();
		}
	}

	static string ObjectType() {
		return "duckdb_ai_chats";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	static shared_ptr<ChatList> Get(ClientContext &context) {
		return ObjectCache::GetObjectCache(context).GetOrCreate<ChatList>(ObjectType());
	}

	void Add(const std::shared_ptr<Chat> &chat) {
		std::lock_guard<std::mutex> guard(mutex);
		idx_t open = 0;
		for (auto &entry : chats) {
			open += entry.second->tenant == chat->tenant && !entry.second->IsFinished();
		}
		if (open >= MAX_OPEN_CHATS) {
			throw InvalidInputException("ai_chat_start: %llu answers are already being written. Wait for one to end, "
			                            "or stop one with CALL ai_chat_cancel(chat_id)",
			                            static_cast<unsigned long long>(open));
		}
		if (!watching) {
			if (watcher.joinable()) {
				watcher.join();
			}
			next_check = Clock::now() + CHECK_INTERVAL;
			watcher = std::thread([this]() { Watch(); });
			watching = true;
		}
		chats[chat->id] = chat;
	}

	void Remove(const string &id) {
		std::lock_guard<std::mutex> guard(mutex);
		chats.erase(id);
	}

	//! Wakes up the readers at this time, or before.
	void WakeReaders(Clock::time_point time) {
		std::lock_guard<std::mutex> guard(mutex);
		if (time < next_check) {
			next_check = time;
			wake.notify_all();
		}
	}

	std::shared_ptr<Chat> Find(ClientContext &context, const string &function_name, const string &id) {
		auto tenant = LockedTenant(context);
		std::lock_guard<std::mutex> guard(mutex);
		auto entry = chats.find(id);
		if (entry == chats.end() || (!tenant.empty() && entry->second->tenant != tenant)) {
			throw InvalidInputException("%s: there is no answer with this chat_id. An answer is kept in memory for 10 "
			                            "minutes after the last read",
			                            function_name);
		}
		return entry->second;
	}

private:
	void Watch() {
		std::unique_lock<std::mutex> guard(mutex);
		while (!closed && !chats.empty()) {
			if (wake.wait_until(guard, next_check) != std::cv_status::timeout) {
				continue;
			}
			next_check = Clock::now() + CHECK_INTERVAL;
			auto all = chats;
			// Readers that wake up can look for a chat at once.
			guard.unlock();
			std::vector<string> forgotten;
			for (auto &entry : all) {
				if (!entry.second->Check()) {
					forgotten.push_back(entry.first);
				}
			}
			all.clear();
			guard.lock();
			for (auto &id : forgotten) {
				chats.erase(id);
			}
		}
		watching = false;
	}

	std::mutex mutex;
	std::condition_variable wake;
	std::unordered_map<string, std::shared_ptr<Chat>> chats;
	Clock::time_point next_check;
	std::thread watcher;
	bool watching = false;
	bool closed = false;
};

struct ChatStartState : public GlobalTableFunctionState {
	bool started = false;
};

unique_ptr<FunctionData> ChatStartBind(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"chat_id"};
	return_types = {LogicalType::VARCHAR};
	return BindChatRequest(context, input, "ai_chat_start");
}

unique_ptr<GlobalTableFunctionState> ChatStartInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ChatStartState>();
}

void ChatStart(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<ChatStartState>();
	if (state.started) {
		return;
	}
	state.started = true;
	auto &request = data.bind_data->Cast<ChatRequest>();
	if (request.conversation.IsNull()) {
		throw InvalidInputException("ai_chat_start needs a conversation to answer, but it is NULL");
	}
	auto list = ChatList::Get(context);
	auto chat = std::make_shared<Chat>(context);
	list->Add(chat);
	try {
		TrackBackgroundWork(context, chat);
		chat->Start(context, request, chat);
	} catch (...) {
		list->Remove(chat->id);
		throw;
	}
	output.data[0].SetValue(0, Value(chat->id));
	output.SetChildCardinality(1);
}

struct ChatReadBindData : public TableFunctionData {
	string id;
	idx_t position = 0;
	bool cancel = false;
};

struct ChatReadState : public GlobalTableFunctionState {
	~ChatReadState() override {
		if (chat) {
			chat->EndRead();
		}
	}

	std::shared_ptr<Chat> chat;
	Clock::time_point deadline;
	bool done = false;
};

unique_ptr<FunctionData> ChatReadBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                      vector<Identifier> &names) {
	auto result = make_uniq<ChatReadBindData>();
	if (!input.inputs[0].IsNull()) {
		result->id = StringValue::Get(input.inputs[0]);
	}
	auto position = input.named_parameters.find("position");
	if (position != input.named_parameters.end() && !position->second.IsNull()) {
		auto value = position->second.GetValue<int64_t>();
		if (value < 0) {
			throw BinderException("ai_chat_read position must be 0 or the position of the last row that you read");
		}
		result->position = NumericCast<idx_t>(value);
	}
	names = {"text", "position", "finished", "error", "provider", "model"};
	return_types = {LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::BOOLEAN,
	                LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	return std::move(result);
}

unique_ptr<FunctionData> ChatCancelBind(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = ChatReadBind(context, input, return_types, names);
	result->Cast<ChatReadBindData>().cancel = true;
	return result;
}

unique_ptr<GlobalTableFunctionState> ChatReadInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &request = input.bind_data->Cast<ChatReadBindData>();
	auto result = make_uniq<ChatReadState>();
	auto chat = ChatList::Get(context)->Find(context, request.cancel ? "ai_chat_cancel" : "ai_chat_read", request.id);
	chat->BeginRead();
	result->chat = std::move(chat);
	// A read without new text returns before it reaches the time limit for queries, so that the client can go on.
	auto limit = std::chrono::milliseconds(Settings::Get<MaxExecutionTimeSetting>(context));
	result->deadline = Clock::now() + (limit.count() ? std::min(limit / 2, LONGEST_READ) : LONGEST_READ);
	return std::move(result);
}

void ChatRead(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<ChatReadState>();
	if (state.done) {
		return;
	}
	auto &request = data.bind_data->Cast<ChatReadBindData>();
	auto &chat = *state.chat;
	auto &stream = *chat.stream;
	if (request.cancel) {
		chat.Stop(context);
	}
	ChatList::Get(context)->WakeReaders(state.deadline);
	std::unique_lock<std::mutex> guard(stream.stream_lock);
	auto &pieces = stream.pieces;
	if (request.position > pieces.size()) {
		throw InvalidInputException("ai_chat_read: this answer has no position %llu yet. Pass the position of the last "
		                            "row that you read",
		                            static_cast<unsigned long long>(request.position));
	}
	if (!stream.Wait(context, data, guard, [&]() {
		    return stream.finished || pieces.size() > request.position || Clock::now() >= state.deadline;
	    })) {
		return;
	}
	state.done = true;
	// Text that arrived before an error comes first, and the next read fails.
	bool unread_text = pieces.size() > request.position;
	if (!unread_text && !request.cancel) {
		if (chat.unread) {
			throw InvalidInputException("ai_chat_read: this answer was stopped because nobody read it for 60 seconds");
		}
		if (stream.failure && !stream.cancelled) {
			std::rethrow_exception(stream.failure);
		}
	}
	string text;
	string error;
	for (idx_t i = request.position; i < pieces.size(); i++) {
		text += pieces[i].text;
		error = pieces[i].error;
	}
	auto model = pieces.empty() ? ModelIdentity() : pieces.back().model;
	bool failed = chat.unread || (stream.failure && !stream.cancelled);
	bool complete = stream.finished && (request.cancel || !failed);
	output.data[0].SetValue(0, Value(text));
	output.data[1].SetValue(0, Value::BIGINT(NumericCast<int64_t>(pieces.size())));
	output.data[2].SetValue(0, Value::BOOLEAN(complete));
	output.data[3].SetValue(0, TextOrNull(error));
	output.data[4].SetValue(0, TextOrNull(model.provider));
	output.data[5].SetValue(0, TextOrNull(model.model));
	output.SetChildCardinality(1);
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

TableFunction ChatStartFunction() {
	return TableFunction("ai_chat_start", {LogicalType::ANY}, ChatStart, ChatStartBind, ChatStartInit);
}

void RegisterChatReaders(ExtensionLoader &loader) {
	TableFunction read("ai_chat_read", {LogicalType::VARCHAR}, ChatRead, ChatReadBind, ChatReadInit);
	TypedKwargs options;
	options.Add(Identifier("position"), LogicalType::BIGINT);
	read.GetSignature().AddTypedKwargs("options", std::move(options));
	RegisterDocumentedFunction(loader, std::move(read));
	RegisterDocumentedFunction(
	    loader, TableFunction("ai_chat_cancel", {LogicalType::VARCHAR}, ChatRead, ChatCancelBind, ChatReadInit));
}

} // namespace duckdb_ai
} // namespace duckdb
