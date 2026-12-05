// Chat-completion reply parsing: content shapes, reasoning_content fallback, usage.
#include "paperclip/net/model.h"

#include "test_framework.h"

namespace {

pc::ChatReply parse(const std::string& body) {
    pc::ChatReply reply;
    const bool ok = pc::parseChatCompletionBody(body, reply);
    (void)ok;  // callers assert on reply.ok / reply.error instead
    return reply;
}

}  // namespace

PC_TEST(model_reply, plain_string_content) {
    const auto reply = parse(R"({"choices":[{"finish_reason":"stop","message":{
        "role":"assistant","content":"hello <see/>"}}],
        "usage":{"prompt_tokens":12,"completion_tokens":3}})");
    PC_CHECK(reply.ok);
    PC_CHECK_STR_EQ(reply.text, "hello <see/>");
    PC_CHECK_STR_EQ(reply.finishReason, "stop");
    PC_CHECK_EQ(reply.promptTokens, 12);
    PC_CHECK_EQ(reply.completionTokens, 3);
}

PC_TEST(model_reply, content_parts_array) {
    const auto reply = parse(R"({"choices":[{"finish_reason":"stop","message":{
        "content":[{"type":"text","text":"part one "},{"type":"text","text":"part two"},
                   {"type":"image_url","image_url":{"url":"data:,"}}]}}]})");
    PC_CHECK(reply.ok);
    PC_CHECK_STR_EQ(reply.text, "part one part two");
}

PC_TEST(model_reply, empty_content_falls_back_to_reasoning) {
    // ginka in front of deepseek-v4.x answers with content="" and the whole turn in
    // reasoning_content; dropping it aborts a good step as "模型返回空内容".
    const auto reply = parse(R"({"choices":[{"finish_reason":"stop","message":{
        "role":"assistant","content":"","reasoning_content":"Now fill the form.\n<type target=\"用户名\" text=\"alice\"/>"}}]})");
    PC_CHECK(reply.ok);
    PC_CHECK(reply.text.find("<type") != std::string::npos);
    PC_CHECK(reply.text.find("fill the form") != std::string::npos);
}

PC_TEST(model_reply, whitespace_content_falls_back_to_reasoning) {
    const auto reply = parse(R"({"choices":[{"finish_reason":"stop","message":{
        "content":"   \n ","reasoning_content":"real answer"}}]})");
    PC_CHECK(reply.ok);
    PC_CHECK_STR_EQ(reply.text, "real answer");
}

PC_TEST(model_reply, content_wins_over_reasoning) {
    const auto reply = parse(R"({"choices":[{"finish_reason":"stop","message":{
        "content":"visible answer","reasoning_content":"hidden thinking"}}]})");
    PC_CHECK(reply.ok);
    PC_CHECK_STR_EQ(reply.text, "visible answer");
}

PC_TEST(model_reply, empty_everywhere_stays_empty) {
    const auto reply = parse(R"({"choices":[{"finish_reason":"stop","message":{
        "content":"","reasoning_content":"  "}}]})");
    PC_CHECK(reply.ok);
    PC_CHECK(reply.text.empty());
}

PC_TEST(model_reply, rejects_bodies_without_choices) {
    const auto noChoices = parse(R"({"error":{"message":"bad key"}})");
    PC_CHECK(!noChoices.ok);
    PC_CHECK(noChoices.error.find("bad key") != std::string::npos);

    const auto empty = parse(R"({"choices":[]})");
    PC_CHECK(!empty.ok);
    PC_CHECK_STR_EQ(empty.error, "no_choices");

    const auto malformed = parse("not json");
    PC_CHECK(!malformed.ok);
    PC_CHECK(malformed.error.find("json_parse") == 0);
}

PC_TEST(model_reply, null_finish_reason_still_usable) {
    // Several gateways return finish_reason:null (or omit it) together with a normal
    // completion. A null must not become a fatal "invalid_finish_reason", otherwise a
    // perfectly good answer is thrown away as "模型未正常结束，未执行任何工具".
    const auto reply = parse(R"({"choices":[{"finish_reason":null,"message":{
        "content":"x"}}]})");
    PC_CHECK(reply.ok);
    PC_CHECK(reply.finishReason.empty());
    PC_CHECK_STR_EQ(reply.text, "x");
    const auto missing = parse(R"({"choices":[{"message":{"content":"y"}}]})");
    PC_CHECK(missing.ok);
    PC_CHECK(missing.finishReason.empty());
    const auto length = parse(R"({"choices":[{"finish_reason":"length","message":{
        "content":"z"}}]})");
    PC_CHECK_STR_EQ(length.finishReason, "length");
}
