#include "duckdb_ai_response_schema.hpp"

#include "duckdb_ai_text.hpp"
#include "duckdb_ai_yyjson.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

namespace {

using duckdb_yyjson::yyjson_mut_doc;
using duckdb_yyjson::yyjson_mut_val;

//! The schemas that a provider accepts with "strict", which guarantees the format of a reply.
enum class StrictSchemas : uint8_t {
	ANY,
	//! No conditions, such as "not" and "if".
	NO_CONDITIONS,
	//! Also no free-form objects, combined schemas or recursion. This is what Cerebras documents.
	CLOSED,
	//! Also no optional properties, but recursion. These are OpenAI's rules.
	ALL_REQUIRED,
	NONE
};

struct SchemaRules {
	//! An object must forbid the properties that it does not list.
	bool closed_objects = false;
	StrictSchemas strict = StrictSchemas::ANY;
	//! Limits on a value that the provider does not support, except for the values below.
	std::vector<std::string> limits;
	std::vector<std::string> formats;
	bool one_item = false;
};

SchemaRules RulesFor(const std::string &provider, const std::string &model) {
	SchemaRules rules;
	auto add_limits = [&](std::initializer_list<const char *> limits) {
		rules.limits.insert(rules.limits.end(), limits.begin(), limits.end());
	};
	auto add_common_limits = [&]() {
		add_limits(
		    {"minimum", "exclusiveMinimum", "maximum", "exclusiveMaximum", "multipleOf", "minItems", "maxItems"});
	};
	auto add_rare_limits = [&]() {
		add_limits({"contains", "minContains", "maxContains", "uniqueItems", "minProperties", "maxProperties",
		            "propertyNames"});
	};
	auto is_one_of = [&](std::initializer_list<const char *> names) {
		return std::find(names.begin(), names.end(), provider) != names.end();
	};
	auto name = LowerAscii(model);
	auto has_name = [&](const char *part) {
		return name.find(part) != std::string::npos;
	};
	// Gateways pass the schema on, so the rules of Claude depend on the model.
	auto claude = provider == "anthropic" || has_name("claude-");
	// Bedrock has models of OpenAI's own API next to the open gpt-oss.
	auto bedrock_gpt = provider == "bedrock" && has_name("openai.gpt-") && !has_name("gpt-oss");
	if (claude || (provider == "bedrock" && !bedrock_gpt)) {
		rules.closed_objects = true;
		rules.one_item = true;
		rules.formats = {"date-time", "time", "date", "duration", "email", "hostname", "uri", "ipv4", "ipv6", "uuid"};
		add_common_limits();
		add_rare_limits();
		add_limits({"format"});
		if (provider == "bedrock") {
			add_limits({"minLength", "maxLength"});
		}
	} else if (bedrock_gpt || is_one_of({"openai", "azure", "groq", "openrouter", "vercel", "snowflake", "huggingface",
	                                     "openai_compatible"})) {
		rules.closed_objects = true;
		// Groq has no guarantee for its safety model.
		auto best_effort = provider == "groq" && has_name("safeguard");
		rules.strict = best_effort ? StrictSchemas::NONE : StrictSchemas::ALL_REQUIRED;
		add_rare_limits();
		add_limits({"format", "default"});
		if (provider == "azure") {
			add_common_limits();
			add_limits({"minLength", "maxLength", "pattern"});
		} else {
			rules.formats = {"date-time", "time", "date", "duration", "email", "hostname", "ipv4", "ipv6", "uuid"};
		}
	} else if (provider == "cohere") {
		rules.formats = {"date-time", "time", "date", "uuid"};
		add_common_limits();
		add_rare_limits();
		add_limits({"minLength", "maxLength", "format"});
	} else if (provider == "cerebras") {
		rules.closed_objects = true;
		rules.strict = StrictSchemas::CLOSED;
		add_rare_limits();
		add_limits({"minItems", "maxItems", "minLength", "maxLength", "pattern", "format", "examples"});
	} else if (provider == "volcengine") {
		rules.closed_objects = true;
		rules.strict = StrictSchemas::NO_CONDITIONS;
		add_common_limits();
		add_rare_limits();
		add_limits({"minLength", "maxLength", "pattern", "format"});
	} else if (provider == "dashscope") {
		add_limits({"multipleOf", "contains", "minContains", "maxContains", "uniqueItems", "additionalItems",
		            "propertyNames", "patternProperties"});
	} else if (provider == "mistral") {
		rules.closed_objects = true;
	}
	return rules;
}

std::string MutableJson(yyjson_mut_val *value) {
	size_t length = 0;
	auto json = duckdb_yyjson::yyjson_mut_val_write(value, 0, &length);
	if (!json) {
		throw InvalidInputException("AI option \"response_schema\" cannot be written as JSON");
	}
	std::string result(json, length);
	free(json);
	return result;
}

class SchemaAdapter {
public:
	SchemaAdapter(const SchemaRules &rules, yyjson_mut_doc *doc)
	    : rules(rules), doc(doc), root(duckdb_yyjson::yyjson_mut_doc_get_root(doc)) {
	}

	void Adapt() {
		FindReferences(root, true);
		for (idx_t i = 0; i < combined.size(); i++) {
			FindReferences(combined[i], false);
		}
		Adapt(root, true);
		if (rules.strict == StrictSchemas::CLOSED || rules.strict == StrictSchemas::ALL_REQUIRED) {
			strict = strict && duckdb_yyjson::yyjson_mut_equals_str(Get(root, "type"), "object");
		}
		if (rules.strict == StrictSchemas::CLOSED) {
			strict = strict && Has(root, "properties") && !Has(root, "anyOf") && !IsRecursive(root);
		}
	}

	bool changed = false;
	bool strict = true;

private:
	static yyjson_mut_val *Get(yyjson_mut_val *schema, const char *keyword) {
		return duckdb_yyjson::yyjson_mut_obj_get(schema, keyword);
	}

	static bool Has(yyjson_mut_val *schema, const char *keyword) {
		return Get(schema, keyword) != nullptr;
	}

	static size_t Count(yyjson_mut_val *schema, std::initializer_list<const char *> keywords) {
		return std::count_if(keywords.begin(), keywords.end(),
		                     [&](const char *keyword) { return Has(schema, keyword); });
	}

	static bool HasAny(yyjson_mut_val *schema, std::initializer_list<const char *> keywords) {
		return Count(schema, keywords) > 0;
	}

	template <class VISIT>
	static void VisitMembers(yyjson_mut_val *object, const VISIT &visit) {
		auto members = duckdb_yyjson::yyjson_mut_obj_iter_with(object);
		while (auto key = duckdb_yyjson::yyjson_mut_obj_iter_next(&members)) {
			visit(key, duckdb_yyjson::yyjson_mut_obj_iter_get_val(key));
		}
	}

	//! Whether one keyword alone decides which properties an object has.
	static bool HasOnePart(yyjson_mut_val *schema) {
		if (HasAny(schema, {"if", "not", "dependentSchemas", "dependencies", "unevaluatedProperties"})) {
			return false;
		}
		auto parts = duckdb_yyjson::yyjson_mut_arr_size(Get(schema, "allOf"));
		for (auto keyword : {"properties", "patternProperties", "anyOf", "oneOf", "$ref"}) {
			parts += Has(schema, keyword);
		}
		return parts <= 1;
	}

	//! Calls visit(child, closable) for the schemas in a schema. The parts that apply to the same object decide
	//! together which properties it has. None of them can forbid the properties of the others, so they are not
	//! closable.
	template <class VISIT>
	static void VisitSchemas(yyjson_mut_val *schema, bool closable, const VISIT &visit) {
		for (auto keyword : {"properties", "patternProperties", "$defs", "definitions"}) {
			VisitMembers(Get(schema, keyword), [&](yyjson_mut_val *, yyjson_mut_val *child) { visit(child, true); });
		}
		VisitMembers(Get(schema, "dependentSchemas"),
		             [&](yyjson_mut_val *, yyjson_mut_val *child) { visit(child, false); });
		auto visit_all = [&](const char *keyword, bool child_closable) {
			auto children = Get(schema, keyword);
			if (duckdb_yyjson::yyjson_mut_is_obj(children)) {
				visit(children, child_closable);
			}
			yyjson_mut_val *child;
			size_t index, count;
			yyjson_mut_arr_foreach(children, index, count, child) {
				visit(child, child_closable);
			}
		};
		for (auto keyword : {"items", "additionalItems", "additionalProperties", "prefixItems"}) {
			visit_all(keyword, true);
		}
		closable = closable && HasOnePart(schema);
		for (auto keyword : {"anyOf", "oneOf", "allOf", "then", "else"}) {
			visit_all(keyword, closable);
		}
	}

	//! The schema in this document that a schema refers to, or nullptr.
	yyjson_mut_val *FindTarget(yyjson_mut_val *schema) const {
		auto reference = Get(schema, "$ref");
		if (!duckdb_yyjson::yyjson_mut_is_str(reference)) {
			return nullptr;
		}
		auto path = StringUtil::URLDecode(duckdb_yyjson::yyjson_mut_get_str(reference));
		return StartsWith(path, "#") ? duckdb_yyjson::yyjson_mut_ptr_getn(root, path.data() + 1, path.size() - 1)
		                             : nullptr;
	}

	//! Whether a reference leads back to a schema that contains it.
	bool IsRecursive(yyjson_mut_val *schema) {
		auto entry = is_open.emplace(schema, true);
		if (!entry.second) {
			return entry.first->second;
		}
		auto target = FindTarget(schema);
		auto recursive = target && IsRecursive(target);
		VisitSchemas(schema, false, [&](yyjson_mut_val *child, bool) { recursive = recursive || IsRecursive(child); });
		is_open[schema] = false;
		return recursive;
	}

	//! A reference can combine an object with other schemas, and its path can name a keyword that UseAnyOf replaces.
	void FindReferences(yyjson_mut_val *schema, bool closable) {
		auto target = FindTarget(schema);
		if (target) {
			auto path = StringUtil::URLDecode(duckdb_yyjson::yyjson_mut_get_str(Get(schema, "$ref")));
			if (StringUtil::Contains(path, "/oneOf/") || StringUtil::Contains(path, "/allOf/")) {
				keep_keywords = true;
			}
			if (!(closable && HasOnePart(schema)) && !IsCombined(target)) {
				combined.push_back(target);
			}
		}
		VisitSchemas(schema, closable,
		             [&](yyjson_mut_val *child, bool child_closable) { FindReferences(child, child_closable); });
	}

	bool IsCombined(yyjson_mut_val *schema) const {
		return std::find(combined.begin(), combined.end(), schema) != combined.end();
	}

	void Adapt(yyjson_mut_val *schema, bool closable) {
		if (!duckdb_yyjson::yyjson_mut_is_obj(schema)) {
			// "true" stands for any value.
			strict = rules.strict == StrictSchemas::ANY;
			return;
		}
		UseAnyOf(schema);
		closable = closable && !IsCombined(schema);
		if (rules.closed_objects && closable && HasOnePart(schema) && Has(schema, "properties") &&
		    !Has(schema, "additionalProperties")) {
			duckdb_yyjson::yyjson_mut_obj_add_false(doc, schema, "additionalProperties");
			changed = true;
		}
		DescribeLimits(schema);
		strict = strict && AllowsStrict(schema);
		VisitSchemas(schema, closable,
		             [&](yyjson_mut_val *child, bool child_closable) { Adapt(child, child_closable); });
	}

	//! Providers accept anyOf, but often no oneOf, allOf, or other keywords next to a reference.
	void UseAnyOf(yyjson_mut_val *schema) {
		if (Has(schema, "anyOf")) {
			return;
		}
		if (Has(schema, "oneOf") && !keep_keywords) {
			// A reply that matches one schema also matches any. Only the validation here sees the difference.
			duckdb_yyjson::yyjson_mut_obj_rename_key(doc, schema, "oneOf", "anyOf");
		} else if (duckdb_yyjson::yyjson_mut_arr_size(Get(schema, "allOf")) == 1 && !keep_keywords) {
			duckdb_yyjson::yyjson_mut_obj_rename_key(doc, schema, "allOf", "anyOf");
		} else if (Has(schema, "$ref") && duckdb_yyjson::yyjson_mut_obj_size(schema) > 1 &&
		           !HasAny(schema, {"$defs", "definitions"})) {
			auto reference = duckdb_yyjson::yyjson_mut_obj(doc);
			duckdb_yyjson::yyjson_mut_obj_add_val(doc, reference, "$ref",
			                                      duckdb_yyjson::yyjson_mut_obj_remove_key(schema, "$ref"));
			auto schemas = duckdb_yyjson::yyjson_mut_obj_add_arr(doc, schema, "anyOf");
			duckdb_yyjson::yyjson_mut_arr_append(schemas, reference);
		} else {
			return;
		}
		changed = true;
	}

	void DescribeLimits(yyjson_mut_val *schema) {
		std::string limits;
		for (auto &keyword : rules.limits) {
			auto value = Get(schema, keyword.c_str());
			if (!value) {
				continue;
			}
			auto json = MutableJson(value);
			if ((rules.one_item && keyword == "minItems" && (json == "0" || json == "1")) ||
			    (keyword == "format" && IsAcceptedFormat(json))) {
				continue;
			}
			limits += (limits.empty() ? "" : ", ") + keyword + ": " + json;
			duckdb_yyjson::yyjson_mut_obj_remove_key(schema, keyword.c_str());
		}
		if (limits.empty()) {
			return;
		}
		changed = true;
		auto description = Get(schema, "description");
		if (duckdb_yyjson::yyjson_mut_is_str(description)) {
			limits = std::string(duckdb_yyjson::yyjson_mut_get_str(description),
			                     duckdb_yyjson::yyjson_mut_get_len(description)) +
			         " (" + limits + ")";
		}
		duckdb_yyjson::yyjson_mut_obj_put(schema, duckdb_yyjson::yyjson_mut_str(doc, "description"),
		                                  duckdb_yyjson::yyjson_mut_strncpy(doc, limits.data(), limits.size()));
	}

	bool IsAcceptedFormat(const std::string &json) {
		return std::any_of(rules.formats.begin(), rules.formats.end(),
		                   [&](const std::string &format) { return json == "\"" + format + "\""; });
	}

	bool AllowsStrict(yyjson_mut_val *schema) const {
		switch (rules.strict) {
		case StrictSchemas::ANY:
			return true;
		case StrictSchemas::NONE:
			return false;
		case StrictSchemas::NO_CONDITIONS:
			return !HasAny(schema, {"not", "if", "then", "else", "dependentRequired", "dependentSchemas",
			                        "dependencies", "patternProperties", "additionalItems"});
		case StrictSchemas::CLOSED:
			// Cerebras rejects every keyword that its documentation does not list.
			if (Count(schema, {"type", "enum", "const", "anyOf", "$ref", "$defs", "items", "prefixItems", "properties",
			                   "required", "additionalProperties"}) +
			        Count(schema, {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf", "title",
			                       "description", "default", "$schema"}) <
			    duckdb_yyjson::yyjson_mut_obj_size(schema)) {
				return false;
			}
			break;
		case StrictSchemas::ALL_REQUIRED:
			if (HasAny(schema, {"allOf", "oneOf", "not", "if", "then", "else", "dependentRequired", "dependentSchemas",
			                    "dependencies", "patternProperties", "unevaluatedProperties", "unevaluatedItems",
			                    "prefixItems"})) {
				return false;
			}
			break;
		}
		if (!HasAny(schema, {"type", "anyOf", "$ref"})) {
			return false;
		}
		auto items = Get(schema, "items");
		auto closed_tuple = Has(schema, "prefixItems") && duckdb_yyjson::yyjson_mut_is_false(items);
		if (AllowsType(schema, "array") && !duckdb_yyjson::yyjson_mut_is_obj(items) && !closed_tuple) {
			return false;
		}
		auto properties = Get(schema, "properties");
		if (!properties && !AllowsType(schema, "object")) {
			return true;
		}
		if (!duckdb_yyjson::yyjson_mut_is_false(Get(schema, "additionalProperties"))) {
			return false;
		}
		if (rules.strict == StrictSchemas::CLOSED) {
			return true;
		}
		auto required = Get(schema, "required");
		bool all_required = true;
		VisitMembers(properties, [&](yyjson_mut_val *key, yyjson_mut_val *) {
			all_required = all_required && Contains(required, duckdb_yyjson::yyjson_mut_get_str(key));
		});
		return all_required;
	}

	static bool AllowsType(yyjson_mut_val *schema, const char *name) {
		auto type = Get(schema, "type");
		return duckdb_yyjson::yyjson_mut_equals_str(type, name) || Contains(type, name);
	}

	static bool Contains(yyjson_mut_val *texts, const char *text) {
		yyjson_mut_val *element;
		size_t index, count;
		yyjson_mut_arr_foreach(texts, index, count, element) {
			if (duckdb_yyjson::yyjson_mut_equals_str(element, text)) {
				return true;
			}
		}
		return false;
	}

	const SchemaRules &rules;
	yyjson_mut_doc *doc;
	yyjson_mut_val *root;
	//! Schemas that a reference combines with others.
	std::vector<yyjson_mut_val *> combined;
	//! The schemas that IsRecursive has seen, and whether it is still inside them.
	std::unordered_map<yyjson_mut_val *, bool> is_open;
	bool keep_keywords = false;
};

} // namespace

ProviderSchema SchemaForProvider(const std::string &provider, const std::string &model, const std::string &schema) {
	ProviderSchema result {schema, true};
	auto rules = RulesFor(provider, model);
	if (!rules.closed_objects && rules.limits.empty()) {
		return result;
	}
	std::string error;
	// Numbers keep their text, such as 1.0 and integers of any size.
	auto source = ReadYyjsonDocument(schema, error, duckdb_yyjson::YYJSON_READ_NUMBER_AS_RAW);
	std::unique_ptr<yyjson_mut_doc, decltype(&duckdb_yyjson::yyjson_mut_doc_free)> doc(
	    source ? duckdb_yyjson::yyjson_doc_mut_copy(source.get(), nullptr) : nullptr,
	    duckdb_yyjson::yyjson_mut_doc_free);
	if (!doc) {
		throw InvalidInputException("AI option \"response_schema\" must be valid JSON: %s", error);
	}
	auto root = duckdb_yyjson::yyjson_mut_doc_get_root(doc.get());
	SchemaAdapter adapter(rules, doc.get());
	adapter.Adapt();
	if (adapter.changed) {
		result.json = MutableJson(root);
	}
	result.strict = adapter.strict;
	return result;
}

} // namespace duckdb_ai
} // namespace duckdb
