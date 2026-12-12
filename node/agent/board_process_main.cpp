// davinci-board-process: the process that runs one board's agent code.
#include "agent/board_process.hpp"

int main(int argc, char** argv) { dv::board_process::run_board_process(argc, argv, {}); }
