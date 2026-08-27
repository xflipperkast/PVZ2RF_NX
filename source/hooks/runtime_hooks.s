	.text
	.align 2
	.global glu_ctor_probe
	.type glu_ctor_probe, %function
glu_ctor_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	mov	x0, x19
	bl	glu_services_created
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	ldp	x29, x30, [sp, #192]
	ldp	x20, x19, [sp, #176]
	ldp	x22, x21, [sp, #160]
	ldp	x24, x23, [sp, #144]
	adrp	x17, glu_ctor_continue
	ldr	x17, [x17, #:lo12:glu_ctor_continue]
	br	x17
	.size glu_ctor_probe, .-glu_ctor_probe

	.align 2
	.global title_state_probe
	.type title_state_probe, %function
title_state_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	mov	x0, x19
	mov	w1, w20
	bl	title_state_changed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	str	w20, [x19, #184]
	ldr	q0, [x9]
	mov	w9, #0x65
	strb	w8, [sp, #32]

	adrp	x8, title_state_continue
	ldr	x8, [x8, #:lo12:title_state_continue]
	br	x8
	.size title_state_probe, .-title_state_probe

	.align 2
	.global title_state6_exit_probe
	.type title_state6_exit_probe, %function
title_state6_exit_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	mov	x0, x19
	ldr	w1, [sp]
	bl	title_state6_exit_observed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	tbz	w0, #0, 1f
	mov	x0, x19
	mov	w1, #12
	adrp	x17, title_state_setter
	ldr	x17, [x17, #:lo12:title_state_setter]
	blr	x17
1:
	adrp	x17, title_state6_exit_continue
	ldr	x17, [x17, #:lo12:title_state6_exit_continue]
	br	x17
	.size title_state6_exit_probe, .-title_state6_exit_probe

	.align 2
	.global purchase_driver_probe
	.type purchase_driver_probe, %function
purchase_driver_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	bl	purchase_driver_created
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	ldr	x8, [x23, #40]
	mov	x21, x0
	movi	v0.2d, #0
	stur	x8, [x29, #-8]
	adrp	x8, purchase_driver_continue
	ldr	x8, [x8, #:lo12:purchase_driver_continue]
	br	x8
	.size purchase_driver_probe, .-purchase_driver_probe

	.align 2
	.global nimble_message_registry_lookup_probe
	.type nimble_message_registry_lookup_probe, %function
nimble_message_registry_lookup_probe:
	add	x0, sp, #0x18
	mov	x1, sp
	bl	nimble_cpp_component_lookup
	ldp	x8, x9, [sp, #0x18]
	adrp	x17, nimble_message_registry_lookup_continue
	ldr	x17, [x17, #:lo12:nimble_message_registry_lookup_continue]
	br	x17
	.size nimble_message_registry_lookup_probe, .-nimble_message_registry_lookup_probe

	.align 2
	.global nimble_cpp_component_get
	.type nimble_cpp_component_get, %function
nimble_cpp_component_get:
	mov	x1, x0
	mov	x0, x8
	b	nimble_cpp_component_lookup
	.size nimble_cpp_component_get, .-nimble_cpp_component_get

	.align 2
	.global nimble_cpp_component_native_lookup
	.type nimble_cpp_component_native_lookup, %function
nimble_cpp_component_native_lookup:
	adrp	x16, nimble_cpp_component_native_get
	ldr	x16, [x16, #:lo12:nimble_cpp_component_native_get]
	cbz	x16, 1f
	mov	x8, x0
	mov	x0, x1
	br	x16
1:
	stp	xzr, xzr, [x0]
	ret
	.size nimble_cpp_component_native_lookup, .-nimble_cpp_component_native_lookup

	.align 2
	.global nimble_message_component_guard_probe
	.type nimble_message_component_guard_probe, %function
nimble_message_component_guard_probe:
	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	mov	x0, x19
	mov	x1, x20
	mov	x2, x21
	mov	x3, x22
	mov	x4, x29
	add	x5, sp, #288
	bl	nimble_message_component_guard_observed

	cmp	w0, #0
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288
	b.eq	1f

	ldr	x8, [x19]
	ldr	x8, [x8, #0x18]
	add	x1, sp, #0x28
	sub	x2, x29, #0x30
	adrp	x17, nimble_message_component_continue
	ldr	x17, [x17, #:lo12:nimble_message_component_continue]
	br	x17
1:
	adrp	x17, nimble_message_component_null_cleanup
	ldr	x17, [x17, #:lo12:nimble_message_component_null_cleanup]
	br	x17
	.size nimble_message_component_guard_probe, .-nimble_message_component_guard_probe

	.align 2
	.global joust_status_guard_probe
	.type joust_status_guard_probe, %function
joust_status_guard_probe:
	adrp	x17, joust_force_update_lookup
	ldr	x17, [x17, #:lo12:joust_force_update_lookup]
	blr	x17
	cbz	x0, 1f
	add	x1, x0, #0x40
	mov	x0, sp
	adrp	x17, joust_version_string_copy
	ldr	x17, [x17, #:lo12:joust_version_string_copy]
	br	x17
1:

	mov	w20, wzr
	adrp	x17, joust_available_rejoin
	ldr	x17, [x17, #:lo12:joust_available_rejoin]
	br	x17
	.size joust_status_guard_probe, .-joust_status_guard_probe

	.align 2
	.global controller_seedchooser_ctor_probe
	.type controller_seedchooser_ctor_probe, %function
controller_seedchooser_ctor_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	bl	controller_seedchooser_ctor_observed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	sub	sp, sp, #0x90
	stp	x29, x30, [sp, #0x40]
	str	x25, [sp, #0x50]
	stp	x24, x23, [sp, #0x60]
	adrp	x17, controller_seedchooser_ctor_continue
	ldr	x17, [x17, #:lo12:controller_seedchooser_ctor_continue]
	br	x17
	.size controller_seedchooser_ctor_probe, .-controller_seedchooser_ctor_probe

	.align 2
	.global controller_letsrock_release_probe
	.type controller_letsrock_release_probe, %function
controller_letsrock_release_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	bl	controller_letsrock_release_observed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	adrp	x17, controller_letsrock_event_string
	ldr	x1, [x17, #:lo12:controller_letsrock_event_string]
	mov	x2, xzr
	adrp	x17, controller_letsrock_event_target
	ldr	x17, [x17, #:lo12:controller_letsrock_event_target]
	blr	x17
	adrp	x17, controller_letsrock_release_continue
	ldr	x17, [x17, #:lo12:controller_letsrock_release_continue]
	br	x17
	.size controller_letsrock_release_probe, .-controller_letsrock_release_probe

	.align 2
	.global account_email_bridge_probe
	.type account_email_bridge_probe, %function
account_email_bridge_probe:

	cbnz	x20, .Laccount_email_bridge_nonnull

	sub	sp, sp, #320
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	mrs	x9, nzcv
	mrs	x10, fpcr
	mrs	x11, fpsr
	str	x9, [sp, #288]
	str	x10, [sp, #296]
	str	x11, [sp, #304]

	bl	account_email_prompt

	ldr	x9, [sp, #288]
	ldr	x10, [sp, #296]
	ldr	x11, [sp, #304]
	msr	nzcv, x9
	msr	fpcr, x10
	msr	fpsr, x11
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #320

	adrp	x17, account_email_bridge_null_return
	ldr	x17, [x17, #:lo12:account_email_bridge_null_return]
	br	x17

.Laccount_email_bridge_nonnull:

	ldr	x8, [x20]
	ldr	x8, [x8, #0x28]
	mov	x1, sp
	sub	x3, x29, #0x40
	adrp	x17, account_email_bridge_nonnull_continue
	ldr	x17, [x17, #:lo12:account_email_bridge_nonnull_continue]
	br	x17
	.size account_email_bridge_probe, .-account_email_bridge_probe

	.align 2
	.global startup_state3_trampoline
	.type startup_state3_trampoline, %function
startup_state3_trampoline:

	sub	sp, sp, #0x60
	stp	x29, x30, [sp, #0x20]
	str	x23, [sp, #0x30]
	stp	x22, x21, [sp, #0x40]
	adrp	x17, startup_state3_continue
	ldr	x17, [x17, #:lo12:startup_state3_continue]
	br	x17
	.size startup_state3_trampoline, .-startup_state3_trampoline

	.align 2
	.global startup_content_refresh_trampoline
	.type startup_content_refresh_trampoline, %function
startup_content_refresh_trampoline:

	sub	sp, sp, #0x70
	stp	x29, x30, [sp, #0x40]
	stp	x22, x21, [sp, #0x50]
	stp	x20, x19, [sp, #0x60]
	adrp	x17, startup_content_refresh_continue
	ldr	x17, [x17, #:lo12:startup_content_refresh_continue]
	br	x17
	.size startup_content_refresh_trampoline, .-startup_content_refresh_trampoline

	.align 2
	.global startup_listener_iter_trampoline
	.type startup_listener_iter_trampoline, %function
startup_listener_iter_trampoline:

	stp	x29, x30, [sp, #-0x20]!
	stp	x20, x19, [sp, #0x10]
	mov	x29, sp
	ldp	x19, x20, [x0]
	adrp	x17, startup_listener_iter_continue
	ldr	x17, [x17, #:lo12:startup_listener_iter_continue]
	br	x17
	.size startup_listener_iter_trampoline, .-startup_listener_iter_trampoline

	.align 2
	.global startup_rm_child_a_trampoline
	.type startup_rm_child_a_trampoline, %function
startup_rm_child_a_trampoline:

	sub	sp, sp, #0x90
	stp	x29, x30, [sp, #0x50]
	stp	x24, x23, [sp, #0x60]
	stp	x22, x21, [sp, #0x70]
	adrp	x17, startup_rm_child_a_continue
	ldr	x17, [x17, #:lo12:startup_rm_child_a_continue]
	br	x17
	.size startup_rm_child_a_trampoline, .-startup_rm_child_a_trampoline

	.align 2
	.global startup_rm_child_b_trampoline
	.type startup_rm_child_b_trampoline, %function
startup_rm_child_b_trampoline:

	stp	x29, x30, [sp, #-0x40]!
	str	x23, [sp, #0x10]
	stp	x22, x21, [sp, #0x20]
	stp	x20, x19, [sp, #0x30]
	adrp	x17, startup_rm_child_b_continue
	ldr	x17, [x17, #:lo12:startup_rm_child_b_continue]
	br	x17
	.size startup_rm_child_b_trampoline, .-startup_rm_child_b_trampoline

	.align 2
	.global startup_rm_child_c_trampoline
	.type startup_rm_child_c_trampoline, %function
startup_rm_child_c_trampoline:

	sub	sp, sp, #0x1b0
	stp	x29, x30, [sp, #0x150]
	stp	x28, x27, [sp, #0x160]
	stp	x26, x25, [sp, #0x170]
	adrp	x17, startup_rm_child_c_continue
	ldr	x17, [x17, #:lo12:startup_rm_child_c_continue]
	br	x17
	.size startup_rm_child_c_trampoline, .-startup_rm_child_c_trampoline

	.align 2
	.global splash_logo_gate_probe
	.type splash_logo_gate_probe, %function
splash_logo_gate_probe:

	sub	sp, sp, #304
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	mov	x1, x0
	mov	x2, x9
	mov	w3, w8
	mov	x0, x19
	bl	splash_logo_gate_should_hold
	str	w0, [sp, #288]
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	ldr	w17, [sp, #288]
	add	sp, sp, #304
	cbnz	w17, .Lsplash_logo_force_return

	cmp	w8, #1
	adrp	x17, splash_logo_gate_continue
	ldr	x17, [x17, #:lo12:splash_logo_gate_continue]
	br	x17

.Lsplash_logo_force_return:
	adrp	x17, splash_logo_gate_return
	ldr	x17, [x17, #:lo12:splash_logo_gate_return]
	br	x17
	.size splash_logo_gate_probe, .-splash_logo_gate_probe

	.align 2
	.global splash_logo_draw_probe
	.type splash_logo_draw_probe, %function
splash_logo_draw_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	bl	splash_logo_draw_observed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	sub	sp, sp, #0xb0
	stp	d9, d8, [sp, #0x40]
	stp	x29, x30, [sp, #0x50]
	stp	x28, x27, [sp, #0x60]
	adrp	x17, splash_logo_draw_continue
	ldr	x17, [x17, #:lo12:splash_logo_draw_continue]
	br	x17
	.size splash_logo_draw_probe, .-splash_logo_draw_probe

	.align 2
	.global state7_async_guard_probe
	.type state7_async_guard_probe, %function
state7_async_guard_probe:

	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	bl	pvz2_state7_async_guard_call
	ldp	x29, x30, [sp], #16
	adrp	x17, state7_async_guard_continue
	ldr	x17, [x17, #:lo12:state7_async_guard_continue]
	br	x17
	.size state7_async_guard_probe, .-state7_async_guard_probe

	.align 2
	.global network_table_defer_gate_probe
	.type network_table_defer_gate_probe, %function
network_table_defer_gate_probe:

	sub	sp, sp, #0x40
	stp	x0, x1, [sp, #0x00]
	stp	x2, x3, [sp, #0x10]
	stp	x29, x30, [sp, #0x20]
	mov	x0, x1
	bl	pvz2_network_descriptor_defer_gate
	str	w0, [sp, #0x30]
	ldp	x29, x30, [sp, #0x20]
	ldp	x2, x3, [sp, #0x10]
	ldp	x0, x1, [sp, #0x00]
	ldr	w17, [sp, #0x30]
	add	sp, sp, #0x40
	cbnz	w17, 1f

	sub	sp, sp, #0x80
	stp	x29, x30, [sp, #0x40]
	str	x23, [sp, #0x50]
	stp	x22, x21, [sp, #0x60]
	adrp	x17, network_table_load_continue
	ldr	x17, [x17, #:lo12:network_table_load_continue]
	br	x17
1:
	ret
	.size network_table_defer_gate_probe, .-network_table_defer_gate_probe

	.align 2
	.global state7_worker_defer_probe
	.type state7_worker_defer_probe, %function
state7_worker_defer_probe:

	sub	sp, sp, #0x20
	stp	x29, x30, [sp, #0x10]
	add	x1, sp, #0x20
	bl	pvz2_state7_load_tables_with_deferred
	ldp	x29, x30, [sp, #0x10]
	add	sp, sp, #0x20
	adrp	x17, state7_worker_defer_continue
	ldr	x17, [x17, #:lo12:state7_worker_defer_continue]
	br	x17
	.size state7_worker_defer_probe, .-state7_worker_defer_probe

	.align 2
	.global rf_credits_list_finalize_probe
	.type rf_credits_list_finalize_probe, %function
rf_credits_list_finalize_probe:

	stp	x29, x30, [sp, #-0x10]!
	mov	x29, sp
	ldr	x0, [x19, #0xc0]
	bl	rf_credits_inject_native_entry_and_finish
	ldp	x29, x30, [sp], #0x10
	adrp	x17, rf_credits_list_finalize_continue
	ldr	x17, [x17, #:lo12:rf_credits_list_finalize_continue]
	br	x17
	.size rf_credits_list_finalize_probe, .-rf_credits_list_finalize_probe

	.align 2
	.global rf_controller_seedchooser_ctor_probe
	.type rf_controller_seedchooser_ctor_probe, %function
rf_controller_seedchooser_ctor_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	bl	rf_controller_seedchooser_ctor_observed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	stp	x24, x23, [sp, #-0x40]!
	stp	x22, x21, [sp, #0x10]
	stp	x20, x19, [sp, #0x20]
	stp	x29, x30, [sp, #0x30]
	adrp	x17, rf_controller_seedchooser_ctor_continue
	ldr	x17, [x17, #:lo12:rf_controller_seedchooser_ctor_continue]
	br	x17
	.size rf_controller_seedchooser_ctor_probe, .-rf_controller_seedchooser_ctor_probe

	.align 2
	.global rf_controller_board_ctor_probe
	.type rf_controller_board_ctor_probe, %function
rf_controller_board_ctor_probe:

	sub	sp, sp, #288
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x30, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	bl	rf_controller_board_ctor_observed
	ldp	x0, x1, [sp]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x30, [sp, #144]
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	add	sp, sp, #288

	sub	sp, sp, #0x1c0
	stp	x28, x27, [sp, #0x160]
	stp	x26, x25, [sp, #0x170]
	stp	x24, x23, [sp, #0x180]
	adrp	x17, rf_controller_board_ctor_continue
	ldr	x17, [x17, #:lo12:rf_controller_board_ctor_continue]
	br	x17
	.size rf_controller_board_ctor_probe, .-rf_controller_board_ctor_probe

