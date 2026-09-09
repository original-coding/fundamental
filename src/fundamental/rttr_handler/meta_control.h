//
// @author xuyuanwang <469953258@qq.com> 2024/05
//
#pragma once
#ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(disable : 26819 26437 26439 26495 26800 26498) // disable warning 4996
#endif
#include "nlohmann/json.hpp"
#include <rttr/type>
#ifdef _MSC_VER
    #pragma warning(pop)
#endif
#include <set>
#include <string>
#include <string_view>

namespace Fundamental {
using RttrControlMetaDataType = std::set<std::string>;
struct RttrMetaControlOption {
    RttrControlMetaDataType excludeDatas;
    RttrControlMetaDataType includeDatas;
    bool enable_env_replace = false;
    bool apply_env_replace = false;
    rttr::variant env_default_value;
    static std::string ExcludeMetaDataKey();
    static std::string IncludeMetaDataKey();
    static std::string CommentMetaDataKey();
    static std::string EnvReplaceMetaDataKey();
    static std::string EnvDefaultMetaDataKey();
    // Metadata key: "__json_default_value__".
    //
    // Declares a default JSON value for a JSON-typed property. During serialization
    // (to_json / to_json_obj / to_comment_json) a property whose value serializes to
    // null falls back to this default when the metadata exists and holds an
    // nlohmann::json value.
    //
    // Extension (env-replaceable default):
    //   The default value is often the serialized form of another object that is itself
    //   env-replaceable (its fields carry __env_replace__ / __env_default__). In that
    //   case the default acts as a JSON template whose string leaves may contain
    //   "${VAR}" placeholders. To obtain the final env-resolved object, re-parse the
    //   emitted default with from_json / from_json_obj while
    //   RttrDeserializeOption::enable_env_replace is true; the deserializer resolves the
    //   placeholders against the target object type's __env_replace__ metadata.
    static std::string JsonDefaultValueMetaDataKey();
    static bool HasInterSection(const RttrControlMetaDataType& data1, const RttrControlMetaDataType& data2);
    bool ValidateSerialize(const rttr::property& prop) const;
};

using RttrSerializeOption   = RttrMetaControlOption;
using RttrDeserializeOption = RttrMetaControlOption;

} // namespace Fundamental
