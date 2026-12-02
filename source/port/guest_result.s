    .text
    .balign 4
    .global pvz2_guest_indirect_result
    .type pvz2_guest_indirect_result, %function
pvz2_guest_indirect_result:
    mov x16, x0
    mov x0, x1
    mov x1, x2
    mov x8, x3
    br x16
    .size pvz2_guest_indirect_result, .-pvz2_guest_indirect_result
