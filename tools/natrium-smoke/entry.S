.text
.globl _start
.p2align 2
_start:
	// The parent expects 42 only when XNU entered the diagnostic dylinker.
	mov x0, #PROBE_EXIT
	mov x16, #1
	svc #0x80
	brk #0
