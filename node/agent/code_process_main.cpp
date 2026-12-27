// davinci-code-process: the process that runs one board's agent code.
#include "agent/code_process.hpp"

int main(int argc, char** argv) { dv::code_process::run_code_process(argc, argv, {}); }
