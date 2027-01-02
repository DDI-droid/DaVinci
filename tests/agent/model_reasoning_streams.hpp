#pragma once

#include <string>

namespace model_test {

inline std::string claude_reasoning() {
    return R"SSE(event: message_start
data: {"type":"message_start","message":{"id":"msg_reasoning","type":"message","role":"assistant","content":[],"model":"fixture-model","stop_reason":null,"stop_sequence":null,"usage":{"input_tokens":10,"output_tokens":1}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"fixture reasoning"}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"fixture-signature"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: content_block_start
data: {"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"first answer"}}

event: content_block_stop
data: {"type":"content_block_stop","index":1}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"end_turn","stop_sequence":null},"usage":{"output_tokens":7}}

event: message_stop
data: {"type":"message_stop"}

)SSE";
}

inline std::string openai_reasoning() {
    return R"SSE(event: response.output_item.added
data: {"type":"response.output_item.added","output_index":0,"sequence_number":1,"item":{"id":"rs_fixture","type":"reasoning","summary":[]}}

event: response.output_item.done
data: {"type":"response.output_item.done","output_index":0,"sequence_number":2,"item":{"id":"rs_fixture","type":"reasoning","summary":[],"encrypted_content":"fixture-opaque-content"}}

event: response.output_item.added
data: {"type":"response.output_item.added","output_index":1,"sequence_number":3,"item":{"id":"msg_fixture","type":"message","role":"assistant","status":"in_progress","content":[]}}

event: response.output_text.delta
data: {"type":"response.output_text.delta","item_id":"msg_fixture","output_index":1,"content_index":0,"sequence_number":4,"delta":"first answer","logprobs":[]}

event: response.output_item.done
data: {"type":"response.output_item.done","output_index":1,"sequence_number":5,"item":{"id":"msg_fixture","type":"message","role":"assistant","status":"completed","content":[{"type":"output_text","text":"first answer","annotations":[],"logprobs":[]}]}}

event: response.completed
data: {"type":"response.completed","sequence_number":6,"response":{"id":"resp_reasoning","object":"response","status":"completed","output":[{"id":"rs_fixture","type":"reasoning","summary":[],"encrypted_content":"fixture-opaque-content"},{"id":"msg_fixture","type":"message","role":"assistant","status":"completed","content":[{"type":"output_text","text":"first answer","annotations":[],"logprobs":[]}]}],"usage":{"input_tokens":10,"input_tokens_details":{"cached_tokens":0},"output_tokens":7,"output_tokens_details":{"reasoning_tokens":2},"total_tokens":17}}}

)SSE";
}

} // namespace model_test
