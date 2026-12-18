#include "gpu/glsl/Compiler.h"

#include "gpu/glsl/Checker.h"
#include "gpu/glsl/Parser.h"
#include "gpu/glsl/Preprocessor.h"

namespace sashfold::gpu::glsl {

Compiled compile(Stage stage, std::string_view source, Options const& options)
{
    auto shader = std::make_shared<ShaderData>();
    shader->m_stage = stage;
    shader->options = options;
    Log log;
    Preprocessed preprocessed;
    if (!source_characters_allowed(source))
        log.error(0, "the source has a character WebGL takes only in comments");
    if (log.errors() == 0 && preprocess(source, stage, options, log, preprocessed) && log.errors() == 0) {
        Parser parser(*shader, preprocessed, log);
        parser.run();
        if (log.errors() == 0)
            check(*shader, log);
    }
    Compiled compiled;
    compiled.log = log.text();
    if (log.errors() == 0)
        compiled.shader = std::move(shader);
    return compiled;
}

bool source_characters_allowed(std::string_view source)
{
    // Comments may hold anything; outside them only what the language is
    // written in, with the backslash that joins lines.
    for (std::size_t i = 0; i < source.size(); ++i) {
        char const c = source[i];
        if (c == '/' && i + 1 < source.size() && source[i + 1] == '/') {
            while (i < source.size() && source[i] != '\n' && source[i] != '\r')
                ++i;
            continue;
        }
        if (c == '/' && i + 1 < source.size() && source[i + 1] == '*') {
            i += 2;
            while (i < source.size() && !(source[i] == '*' && i + 1 < source.size() && source[i + 1] == '/'))
                ++i;
            ++i;
            continue;
        }
        bool const printing = c >= 32 && c <= 126 && c != '"' && c != '$' && c != '`' && c != '@' && c != '\'';
        bool const spacing = c >= 9 && c <= 13;
        if (!printing && !spacing)
            return false;
    }
    return true;
}

}
