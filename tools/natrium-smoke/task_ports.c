#include <mach/mach.h>
#include <mach/mig_errors.h>
#include <stdio.h>
#include <string.h>

/* Preserve the iOS 16 array API while sending XNU's inline-three-port RPCs. */
union ports_reply {
	mig_reply_error_t error;
	struct {
		mach_msg_header_t head;
		mach_msg_body_t body;
		mach_msg_port_descriptor_t ports[3];
	} ports;
	unsigned char storage[512];
};

static kern_return_t
ports_rpc(mach_msg_header_t *request, union ports_reply *reply)
{
	mach_port_t receive = MACH_PORT_NULL;
	/* New XNU reads 24 option bytes. Older SDKs expose a smaller structure. */
	struct {
		mach_port_options_t options;
		uint64_t padding;
	} construction = { .options = { .flags = MPO_REPLY_PORT } };
	kern_return_t kr = mach_port_construct(mach_task_self(), &construction.options, 0, &receive);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	request->msgh_local_port = receive;
	memcpy(reply, request, request->msgh_size);
	/* The generic iOS 16 mach_msg wrapper classifies this as an MQ call. */
	unsigned descriptors = (request->msgh_bits & MACH_MSGH_BITS_COMPLEX) ? 3 : 0;
	/* mach_msg2_trap is Mach trap 47. The iOS SDK omits its private declaration. */
	register uint64_t argument0 __asm__("x0") = (uintptr_t)reply;
	register uint64_t argument1 __asm__("x1") = 0x0000000200000000ull | MACH_SEND_MSG | MACH_RCV_MSG;
	register uint64_t argument2 __asm__("x2") = ((uint64_t)request->msgh_size << 32) | request->msgh_bits;
	register uint64_t argument3 __asm__("x3") = ((uint64_t)receive << 32) | request->msgh_remote_port;
	register uint64_t argument4 __asm__("x4") = (uint64_t)(uint32_t)request->msgh_id << 32;
	register uint64_t argument5 __asm__("x5") = ((uint64_t)receive << 32) | descriptors;
	register uint64_t argument6 __asm__("x6") = sizeof(*reply);
	register uint64_t argument7 __asm__("x7") = MACH_MSG_TIMEOUT_NONE;
	register int64_t trap __asm__("x16") = -47;
	__asm__ volatile("svc #0x80" : "+r"(argument0) : "r"(argument1), "r"(argument2),
	    "r"(argument3), "r"(argument4), "r"(argument5), "r"(argument6), "r"(argument7),
	    "r"(trap) : "memory", "cc");
	kr = (mach_msg_return_t)argument0;
	mach_port_mod_refs(mach_task_self(), receive, MACH_PORT_RIGHT_RECEIVE, -1);
	if (kr != MACH_MSG_SUCCESS) {
		return kr;
	}
	if (reply->error.Head.msgh_id != request->msgh_id + 100) {
		mach_msg_destroy(&reply->error.Head);
		return MIG_REPLY_MISMATCH;
	}
	return KERN_SUCCESS;
}

static kern_return_t
natrium_ports_register(task_t task, mach_port_array_t ports, mach_msg_type_number_t count)
{
	if (count > 3 || (count && !ports)) {
		return KERN_INVALID_ARGUMENT;
	}
	struct {
		mach_msg_header_t head;
		mach_msg_body_t body;
		mach_msg_port_descriptor_t ports[3];
	} request = { 0 };
	request.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
	    MACH_MSGH_BITS_COMPLEX;
	request.head.msgh_size = sizeof(request);
	request.head.msgh_remote_port = task;
	request.head.msgh_id = 3403;
	request.body.msgh_descriptor_count = 3;
	for (unsigned i = 0; i < 3; i++) {
		request.ports[i].name = i < count ? ports[i] : MACH_PORT_NULL;
		request.ports[i].disposition = MACH_MSG_TYPE_COPY_SEND;
		request.ports[i].type = MACH_MSG_PORT_DESCRIPTOR;
	}
	union ports_reply reply = { 0 };
	kern_return_t kr = ports_rpc(&request.head, &reply);
	if (kr == KERN_SUCCESS) {
		if (reply.error.Head.msgh_bits & MACH_MSGH_BITS_COMPLEX) {
			mach_msg_destroy(&reply.error.Head);
			kr = MIG_TYPE_ERROR;
		} else if (reply.error.Head.msgh_size != sizeof(mig_reply_error_t)) {
			kr = MIG_TYPE_ERROR;
		} else {
			kr = reply.error.RetCode;
		}
	}
	dprintf(2, "natrium ports: register count=%u result=%d\n", count, kr);
	return kr;
}

static kern_return_t
natrium_ports_lookup(task_t task, mach_port_array_t *ports, mach_msg_type_number_t *count)
{
	if (!ports || !count) {
		return KERN_INVALID_ARGUMENT;
	}
	*ports = NULL;
	*count = 0;
	mach_msg_header_t request = { 0 };
	request.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	request.msgh_size = sizeof(request);
	request.msgh_remote_port = task;
	request.msgh_id = 3404;
	union ports_reply reply = { 0 };
	kern_return_t kr = ports_rpc(&request, &reply);
	if (kr != KERN_SUCCESS) {
		dprintf(2, "natrium ports: lookup RPC result=%d\n", kr);
		return kr;
	}
	if (!(reply.error.Head.msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
		kr = reply.error.Head.msgh_size == sizeof(mig_reply_error_t) ? reply.error.RetCode : MIG_TYPE_ERROR;
		dprintf(2, "natrium ports: lookup reply result=%d\n", kr);
		return kr;
	}
	if (reply.ports.head.msgh_size != sizeof(reply.ports) || reply.ports.body.msgh_descriptor_count != 3) {
		mach_msg_destroy(&reply.ports.head);
		return MIG_TYPE_ERROR;
	}
	for (unsigned i = 0; i < 3; i++) {
		if (reply.ports.ports[i].type != MACH_MSG_PORT_DESCRIPTOR) {
			mach_msg_destroy(&reply.ports.head);
			return MIG_TYPE_ERROR;
		}
	}
	vm_address_t array = 0;
	kr = vm_allocate(mach_task_self(), &array, 3 * sizeof(mach_port_t), VM_FLAGS_ANYWHERE);
	if (kr != KERN_SUCCESS) {
		mach_msg_destroy(&reply.ports.head);
		return kr;
	}
	*ports = (mach_port_array_t)array;
	for (unsigned i = 0; i < 3; i++) {
		(*ports)[i] = reply.ports.ports[i].name;
	}
	*count = 3;
	dprintf(2, "natrium ports: lookup count=3 result=0\n");
	return KERN_SUCCESS;
}

static mach_msg_return_t
natrium_mach_msg(mach_msg_header_t *message, mach_msg_option_t options,
    mach_msg_size_t send_size, mach_msg_size_t receive_size, mach_port_name_t receive_port,
    mach_msg_timeout_t timeout, mach_port_name_t notify)
{
	static unsigned errors;
	mach_msg_id_t id = send_size && message ? message->msgh_id : 0;
	mach_msg_return_t result = mach_msg(message, options, send_size, receive_size,
	    receive_port, timeout, notify);
	if (result != MACH_MSG_SUCCESS && errors++ < 24) {
		dprintf(2, "natrium mach_msg: id=%d options=0x%x send=%u receive=%u port=%u result=0x%x\n",
		    id, options, send_size, receive_size, receive_port, result);
	}
	return result;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement; const void *original; } interpose[] = {
	{ natrium_ports_register, mach_ports_register },
	{ natrium_ports_lookup, mach_ports_lookup },
	{ natrium_mach_msg, mach_msg },
};
