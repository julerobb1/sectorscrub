#pragma once

namespace ss {

void install_interrupt_handler();
bool interrupted();
void request_interrupt();
void clear_interrupt();

}  // namespace ss
