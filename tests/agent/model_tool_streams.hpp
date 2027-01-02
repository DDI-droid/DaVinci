#pragma once

#include <string>

namespace model_test {

inline std::string claude_tools() {
    return R"SSE(event: message_start
data: {"type":"message_start","message":{"id":"msg_tools","type":"message","role":"assistant","content":[],"model":"fixture-model","stop_reason":null,"stop_sequence":null,"usage":{"input_tokens":123,"output_tokens":1}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"tool_a","name":"first","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"n\":12"}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"3}"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: content_block_start
data: {"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"tool_b","name":"second","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"n\":45"}}

event: content_block_delta
data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"6}"}}

event: content_block_stop
data: {"type":"content_block_stop","index":1}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"tool_use","stop_sequence":null},"usage":{"output_tokens":12}}

event: message_stop
data: {"type":"message_stop"}

)SSE";
}

inline std::string claude_tool_with_reasoning() {
    return R"SSE(event: message_start
data: {"type":"message_start","message":{"id":"msg_tools","type":"message","role":"assistant","content":[],"model":"fixture-model","stop_reason":null,"stop_sequence":null,"usage":{"input_tokens":10,"output_tokens":1}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"fixture reasoning"}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"fixture-signature"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: content_block_start
data: {"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"tool_a","name":"first","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"n\":12"}}

event: content_block_delta
data: {"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"3}"}}

event: content_block_stop
data: {"type":"content_block_stop","index":1}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"tool_use","stop_sequence":null},"usage":{"output_tokens":12}}

event: message_stop
data: {"type":"message_stop"}

)SSE";
}

inline std::string openai_tools() {
    return R"SSE(event: response.output_item.added
data: {"type":"response.output_item.added","output_index":0,"sequence_number":1,"item":{"id":"item_a","type":"function_call","call_id":"call_a","name":"first","arguments":"","status":"in_progress"}}

event: response.output_item.added
data: {"type":"response.output_item.added","output_index":1,"sequence_number":2,"item":{"id":"item_b","type":"function_call","call_id":"call_b","name":"second","arguments":"","status":"in_progress"}}

event: response.function_call_arguments.delta
data: {"type":"response.function_call_arguments.delta","item_id":"item_a","output_index":0,"sequence_number":3,"delta":"{\"n\":12"}

event: response.function_call_arguments.delta
data: {"type":"response.function_call_arguments.delta","item_id":"item_b","output_index":1,"sequence_number":4,"delta":"{\"n\":45"}

event: response.function_call_arguments.delta
data: {"type":"response.function_call_arguments.delta","item_id":"item_a","output_index":0,"sequence_number":5,"delta":"3}"}

event: response.function_call_arguments.delta
data: {"type":"response.function_call_arguments.delta","item_id":"item_b","output_index":1,"sequence_number":6,"delta":"6}"}

event: response.function_call_arguments.done
data: {"type":"response.function_call_arguments.done","item_id":"item_a","output_index":0,"sequence_number":7,"name":"first","arguments":"{\"n\":123}"}

event: response.output_item.done
data: {"type":"response.output_item.done","output_index":0,"sequence_number":8,"item":{"id":"item_a","type":"function_call","call_id":"call_a","name":"first","arguments":"{\"n\":123}","status":"completed"}}

event: response.function_call_arguments.done
data: {"type":"response.function_call_arguments.done","item_id":"item_b","output_index":1,"sequence_number":9,"name":"second","arguments":"{\"n\":456}"}

event: response.output_item.done
data: {"type":"response.output_item.done","output_index":1,"sequence_number":10,"item":{"id":"item_b","type":"function_call","call_id":"call_b","name":"second","arguments":"{\"n\":456}","status":"completed"}}

event: response.completed
data: {"type":"response.completed","sequence_number":11,"response":{"id":"resp_tools","object":"response","status":"completed","output":[{"id":"item_a","type":"function_call","call_id":"call_a","name":"first","arguments":"{\"n\":123}","status":"completed"},{"id":"item_b","type":"function_call","call_id":"call_b","name":"second","arguments":"{\"n\":456}","status":"completed"}],"usage":{"input_tokens":123,"input_tokens_details":{"cached_tokens":0},"output_tokens":12,"output_tokens_details":{"reasoning_tokens":0},"total_tokens":135}}}

)SSE";
}

} // namespace model_test
