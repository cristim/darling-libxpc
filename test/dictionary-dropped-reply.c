// CFLAGS: -fblocks
/* A reply that is created and then dropped tells the sender that no answer will come, as a message that is
 * dropped without creating a reply does. Checked on macOS 26.7.3. */
#include <xpc/xpc.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *kind(xpc_object_t object)
{
	if (object == NULL)
		return "nothing within 3 seconds";
	if (object == XPC_ERROR_CONNECTION_INTERRUPTED)
		return "interrupted";
	if (object == XPC_ERROR_CONNECTION_INVALID)
		return "invalid";
	return xpc_get_type(object) == XPC_TYPE_DICTIONARY ? "dictionary" : "something else";
}

int main(void)
{
	int failures = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	dispatch_queue_t queue = dispatch_queue_create("replies", NULL);
	xpc_connection_t listener = xpc_connection_create(NULL, queue);
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION)
			return;
		xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t message) {
			if (xpc_get_type(message) != XPC_TYPE_DICTIONARY)
				return;
			int64_t how = xpc_dictionary_get_int64(message, "how");
			xpc_object_t reply = how > 0 ? xpc_dictionary_create_reply(message) : NULL;
			if (how > 1)
				xpc_connection_send_message((xpc_connection_t)peer, reply);
			if (reply != NULL)
				xpc_release(reply);
		});
		xpc_connection_resume((xpc_connection_t)peer);
	});
	xpc_connection_resume(listener);
	xpc_endpoint_t endpoint = xpc_endpoint_create(listener);
	xpc_connection_t client = xpc_connection_create_from_endpoint(endpoint);
	xpc_connection_set_event_handler(client, ^(xpc_object_t event) { printf("client event: %s\n", kind(event)); });
	xpc_connection_resume(client);

	static const char *names[] = { "no reply created", "reply created and dropped", "reply sent" };
	static const char *expected[] = { "interrupted", "interrupted", "dictionary" };
	const int order[] = { 2, 0, 1, 2 };
	for (int i = 0; i < 4; i++) {
		__block xpc_object_t answer = NULL;
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
		xpc_dictionary_set_int64(message, "how", order[i]);
		xpc_connection_send_message_with_reply(client, message, dispatch_get_global_queue(0, 0), ^(xpc_object_t reply) {
			answer = xpc_retain(reply);
			dispatch_semaphore_signal(done);
		});
		xpc_release(message);
		dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
		int ok = strcmp(kind(answer), expected[order[i]]) == 0;
		printf("%s %s: %s\n", ok ? "PASS" : "FAIL", names[order[i]], kind(answer));
		failures += !ok;
	}

	return failures != 0;
}
