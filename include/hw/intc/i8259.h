#ifndef HW_I8259_H
#define HW_I8259_H

/* i8259.c */

typedef struct PICCommonState PICCommonState;

extern PICCommonState *isa_pic;

/*
 * i8259_init()
 *
 * Create a i8259 device on an ISA @bus,
 * connect its output to @parent_irq_in,
 * return an (allocated) array of 16 input IRQs.
 */
qemu_irq *i8259_init(ISABus *bus, qemu_irq parent_irq_in);

/*
 * Create a master/slave i8259 pair on @bus, returning the 16 input IRQs.
 * When @master_pic is non-NULL it receives the master PIC state, allowing
 * machines that provide their own ISA bus to route legacy IRQs.
 */
qemu_irq *i8259_init_pair(ISABus *bus, qemu_irq parent_irq_in,
                          PICCommonState **master_pic);
qemu_irq *kvm_i8259_init(ISABus *bus);
int pic_get_output(PICCommonState *s);
int pic_read_irq(PICCommonState *s);

#endif
