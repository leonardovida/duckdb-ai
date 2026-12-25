#include "duckdb_ai_response_schema.hpp"

#include "duckdb_ai_text.hpp"
#include "duckdb_ai_yyjson.hpp"

#include "duckdb/common/exception.hpp"

#include <algorithm>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

namespace {

using duckdb_yyjson::yyjson_mut_doc;
using duckdb_yyjson::yyjson_mut_val;

struct SchemaRules {
	//! An object must forbid the properties that it does not list.
	bool closed_objects = false;
	//! "strict" is an error with an optional property, with any JSON object as a value, or with combined schemas.
	bool openai_strict = false;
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
	// Gateways pass the schema on, so the rules of Claude depend on the model.
	auto claude = provider == "anthropic" || LowerAscii(model).find("claude-") != std::string::npos;
	if (claude || provider == "bedrock") {
		rules.closed_objects = true;
		rules.one_item = true;
		rules.formats = {"date-time", "time", "date", "duration", "email", "hostname", "uri", "ipv4", "ipv6", "uuid"};
		add_common_limits();
		add_rare_limits();
		add_limits({"format"});
		if (provider == "bedrock") {
			add_limits({"minLength", "maxLength"});
		}
	} else if (is_one_of({"openai", "azure", "groq", "openrouter", "vercel", "snowflake", "huggingface",
	                      "openai_compatible"})) {
		rules.closed_objects = true;
		rules.openai_strict = true;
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
		add_limits({"minItems", "maxItems", "pattern", "format"});
	} else if (provider == "dashscope") {
		add_limits({"multipleOf", "contains", "minContains", "maxContains", "uniqueItems", "propertyNames"});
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
	SchemaAdapter(const SchemaRules &rules, yyjson_mut_doc *doc) : rules(rules), doc(doc) {
	}

	//! Schemas that apply to the same object decide together which properties it has. None of them can forbid the
	//! properties of the others, so they are not closable.
	void Adapt(yyjson_mut_val *schema, bool closable) {
		if (!duckdb_yyjson::yyjson_mut_is_obj(schema)) {
			// "true" stands for any value.
			strict = false;
			return;
		}
		UseAnyOf(schema);
		auto lists_properties = Has(schema, "properties");
		if (rules.closed_objects && closable && lists_properties && !Has(schema, "additionalProperties") &&
		    !HasAny(schema, {"allOf", "anyOf", "oneOf", "$ref", "if", "not", "dependentSchemas", "dependencies",
		                     "patternProperties", "unevaluatedProperties"})) {
			duckdb_yyjson::yyjson_mut_obj_add_false(doc, schema, "additionalProperties");
			changed = true;
		}
		DescribeLimits(schema);
		strict = strict && AllowsStrict(schema);

		for (auto keyword : {"properties", "patternProperties", "$defs", "definitions"}) {
			AdaptMembers(Get(schema, keyword), true);
		}
		for (auto keyword : {"items", "additionalItems", "additionalProperties"}) {
			auto child = Get(schema, keyword);
			if (duckdb_yyjson::yyjson_mut_is_obj(child)) {
				Adapt(child, true);
			}
		}
		AdaptElements(Get(schema, "items"), true);
		AdaptElements(Get(schema, "prefixItems"), true);
		AdaptElements(Get(schema, "anyOf"), closable && !lists_properties);
		AdaptElements(Get(schema, "allOf"), false);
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

	static bool HasAny(yyjson_mut_val *schema, std::initializer_list<const char *> keywords) {
		return std::any_of(keywords.begin(), keywords.end(), [&](const char *keyword) { return Has(schema, keyword); });
	}

	//! Providers accept anyOf, but often no oneOf, allOf, or other keywords next to a reference.
	void UseAnyOf(yyjson_mut_val *schema) {
		if (Has(schema, "anyOf")) {
			return;
		}
		if (Has(schema, "oneOf")) {
			// A reply that matches one schema also matches any. Only the validation here sees the difference.
			duckdb_yyjson::yyjson_mut_obj_rename_key(doc, schema, "oneOf", "anyOf");
		} else if (duckdb_yyjson::yyjson_mut_arr_size(Get(schema, "allOf")) == 1) {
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

	void AdaptMembers(yyjson_mut_val *schemas, bool closable) {
		yyjson_mut_val *key;
		yyjson_mut_val *schema;
		size_t index, count;
		yyjson_mut_obj_foreach(schemas, index, count, key, schema) {
			Adapt(schema, closable);
		}
	}

	void AdaptElements(yyjson_mut_val *schemas, bool closable) {
		yyjson_mut_val *schema;
		size_t index, count;
		yyjson_mut_arr_foreach(schemas, index, count, schema) {
			Adapt(schema, closable);
		}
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

	//! OpenAI guarantees the format of a reply only when the schema leaves nothing open.
	static bool AllowsStrict(yyjson_mut_val *schema) {
		if (!HasAny(schema, {"type", "anyOf", "$ref"}) ||
		    HasAny(schema,
		           {"allOf", "oneOf", "not", "if", "then", "else", "dependentRequired", "dependentSchemas",
		            "dependencies", "patternProperties", "unevaluatedProperties", "unevaluatedItems", "prefixItems"})) {
			return false;
		}
		if (AllowsType(schema, "array") && !duckdb_yyjson::yyjson_mut_is_obj(Get(schema, "items"))) {
			return false;
		}
		auto properties = Get(schema, "properties");
		if (!properties && !AllowsType(schema, "object")) {
			return true;
		}
		if (!duckdb_yyjson::yyjson_mut_is_false(Get(schema, "additionalProperties"))) {
			return false;
		}
		auto required = Get(schema, "required");
		yyjson_mut_val *key;
		yyjson_mut_val *property;
		size_t index, count;
		yyjson_mut_obj_foreach(properties, index, count, key, property) {
			if (!Contains(required, duckdb_yyjson::yyjson_mut_get_str(key))) {
				return false;
			}
		}
		return true;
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
	adapter.Adapt(root, true);
	if (adapter.changed) {
		result.json = MutableJson(root);
	}
	if (rules.openai_strict) {
		result.strict = adapter.strict &&
		                duckdb_yyjson::yyjson_mut_equals_str(duckdb_yyjson::yyjson_mut_obj_get(root, "type"), "object");
	}
	return result;
}

} // namespace duckdb_ai
} // namespace duckdb
