#ifndef TC4X_IRQ_WINDOW_DIAGNOSTIC_H
#define TC4X_IRQ_WINDOW_DIAGNOSTIC_H
extern bool tc4x_irq_window_is_enabled;
void tc4x_irq_window_event(unsigned kind, uint64_t argument);
void tc4x_irq_window_begin(unsigned source);
void tc4x_irq_window_end(unsigned source, bool pending);
#endif
