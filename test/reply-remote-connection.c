// Plain-guest test: which connection xpc_dictionary_get_remote_connection reports for a reply.
// Needs the launchd test service (launchd-service/, plist installed with the tests) to be registered; the service
// answers a "hello" message with a "hello" reply.
//   Documented (xpc_dictionary_get_remote_connection): a dictionary created through xpc_dictionary_create_reply has a
//   connection over which a reply can be sent; "any other dictionary" gets NULL.
//   QUIRK (undocumented, inference only, NEEDS-REAL-MAC): a reply handed to a reply handler, or returned by
//   xpc_connection_send_message_with_reply_sync, reports the connection it arrived on, like a message handed to the
//   event handler. The weak-reference cases pin our choice that the dictionary does not keep the connection alive.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <xpc/xpc.h>
#include <xpc/private.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <string.h>
#include <unistd.h>

#include "launchd-service/service.h"

#define FAIL(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); failures++; } while (0)

static int failures;

// xpc_dictionary_get_remote_connection hands out an autoreleased object, and this program has no autorelease pool of
// its own on the main thread: scope one around each use, or every call would leak a reference on the connection.
extern void* objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void* pool);

static xpc_connection_t remote_of(xpc_object_t reply) {
	void* pool = objc_autoreleasePoolPush();
	xpc_connection_t remote = xpc_dictionary_get_remote_connection(reply);
	objc_autoreleasePoolPop(pool);
	return remote; // only compared, never used: it may be gone
}

static xpc_connection_t make_connection(dispatch_semaphore_t invalid) {
	dispatch_queue_t q = dispatch_queue_create("reply-remote-connection.target", NULL);
	xpc_connection_t conn = xpc_connection_create_mach_service(TEST_SERVICE_NAME, q, 0);
	xpc_connection_set_event_handler(conn, ^(xpc_object_t event) {
		if (event == XPC_ERROR_CONNECTION_INVALID && invalid) {
			dispatch_semaphore_signal(invalid);
		}
	});
	xpc_connection_resume(conn);
	return conn;
}

static xpc_object_t hello(void) {
	xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
	xpc_dictionary_set_uint64(m, MESSAGE_TYPE_KEY, test_service_message_type_hello);
	xpc_dictionary_set_string(m, HELLO_KEY, "hello from the reply-remote-connection test");
	return m;
}

static int is_hello_reply(xpc_object_t reply) {
	return reply && xpc_get_type(reply) == XPC_TYPE_DICTIONARY &&
	       xpc_dictionary_get_uint64(reply, MESSAGE_TYPE_KEY) == test_service_message_type_hello;
}

// the reply must report conn, and conn must still work through the reported object
static void check_reply(const char* label, xpc_connection_t conn, xpc_object_t reply) {
	void* pool = objc_autoreleasePoolPush();
	if (!is_hello_reply(reply)) {
		FAIL("%s: the server did not answer hello with a hello dictionary", label);
		goto out;
	}
	xpc_connection_t remote = xpc_dictionary_get_remote_connection(reply);
	if (remote == NULL) {
		FAIL("%s: xpc_dictionary_get_remote_connection returned NULL for a reply", label);
		goto out;
	}
	if (remote != conn) {
		FAIL("%s: xpc_dictionary_get_remote_connection returned %p, expected the connection %p", label, (void*)remote, (void*)conn);
		goto out;
	}
	if (xpc_connection_get_pid(remote) != xpc_connection_get_pid(conn)) {
		FAIL("%s: the reported connection has pid %d, the original %d", label, (int)xpc_connection_get_pid(remote), (int)xpc_connection_get_pid(conn));
		goto out;
	}
	xpc_object_t again = xpc_connection_send_message_with_reply_sync(remote, hello());
	if (!is_hello_reply(again)) {
		FAIL("%s: a message sent over the reported connection was not answered", label);
	} else {
		printf("PASS: %s\n", label);
	}
	xpc_release(again);
out:
	objc_autoreleasePoolPop(pool);
}

static void run_async(const char* label, dispatch_queue_t replyq) {
	xpc_connection_t conn = make_connection(NULL);
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block xpc_object_t reply = NULL;
	xpc_connection_send_message_with_reply(conn, hello(), replyq, ^(xpc_object_t r) {
		reply = xpc_retain(r);
		dispatch_semaphore_signal(done);
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
		FAIL("%s: no reply within 10 s", label);
		return;
	}
	check_reply(label, conn, reply);
	xpc_release(reply);
	xpc_connection_cancel(conn);
	xpc_release(conn);
}

static void run_sync(void) {
	xpc_connection_t conn = make_connection(NULL);
	xpc_object_t reply = xpc_connection_send_message_with_reply_sync(conn, hello());
	check_reply("sync reply", conn, reply);
	xpc_release(reply);
	xpc_connection_cancel(conn);
	xpc_release(conn);
}

// The dictionary refers to the connection weakly (as the one a message handed to the event handler does): it neither
// keeps a released connection alive nor returns a stale pointer once it is gone.
static void run_weak(const char* label, int sync) {
	dispatch_semaphore_t invalid = dispatch_semaphore_create(0);
	xpc_connection_t conn = make_connection(invalid);
	__block xpc_object_t reply = NULL;
	if (sync) {
		reply = xpc_connection_send_message_with_reply_sync(conn, hello());
	} else {
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		xpc_connection_send_message_with_reply(conn, hello(), NULL, ^(xpc_object_t r) {
			reply = xpc_retain(r);
			dispatch_semaphore_signal(done);
		});
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
			FAIL("%s: no reply within 10 s", label);
			return;
		}
	}
	if (!is_hello_reply(reply) || remote_of(reply) != conn) {
		FAIL("%s: the reply does not report its connection to begin with", label);
		return;
	}
	xpc_connection_cancel(conn);
	if (dispatch_semaphore_wait(invalid, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
		FAIL("%s: no INVALID event within 10 s", label);
		return;
	}
	xpc_release(conn);
	for (int i = 0; i < 500 && remote_of(reply) != NULL; i++) {
		usleep(10000); // the connection is released by libxpc after the INVALID event returns
	}
	if (remote_of(reply) != NULL) {
		FAIL("%s: the reply still reports the connection 5 s after its last release (kept alive, or a stale pointer)", label);
	} else {
		printf("PASS: %s\n", label);
	}
	xpc_release(reply);
}

// An error is delivered instead of a reply (the service does not exist): it is not a message received from the
// peer, so it reports no connection, async and sync.
static void run_error(void) {
	char name[128];
	snprintf(name, sizeof name, "org.darlinghq.test.reply-remote-connection.none.%ld", (long)getpid());
	dispatch_queue_t q = dispatch_queue_create("reply-remote-connection.error", NULL);
	xpc_connection_t conn = xpc_connection_create_mach_service(name, q, 0);
	xpc_connection_set_event_handler(conn, ^(xpc_object_t event) { (void)event; });
	xpc_connection_resume(conn);

	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block int async_is_error = 0, async_has_connection = 0;
	xpc_connection_send_message_with_reply(conn, hello(), NULL, ^(xpc_object_t r) {
		void* pool = objc_autoreleasePoolPush();
		async_is_error = xpc_get_type(r) == XPC_TYPE_ERROR;
		async_has_connection = xpc_dictionary_get_remote_connection(r) != NULL;
		objc_autoreleasePoolPop(pool);
		dispatch_semaphore_signal(done);
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
		FAIL("error reply, async: no reply within 10 s");
		return;
	}
	if (!async_is_error) {
		FAIL("error reply, async: a message to a service that does not exist was not answered with an error");
	} else if (async_has_connection) {
		FAIL("error reply, async: an error reports a remote connection");
	} else {
		printf("PASS: error reply, async, has no remote connection\n");
	}

	xpc_object_t reply = xpc_connection_send_message_with_reply_sync(conn, hello());
	if (xpc_get_type(reply) != XPC_TYPE_ERROR) {
		FAIL("error reply, sync: a message to a service that does not exist was not answered with an error");
	} else if (remote_of(reply) != NULL) {
		FAIL("error reply, sync: an error reports a remote connection");
	} else {
		printf("PASS: error reply, sync, has no remote connection\n");
	}
	xpc_release(reply);
	xpc_connection_cancel(conn);
	xpc_release(conn);
}

// A reply handled after the user released the last reference on the connection, while the connection is still alive
// (its queue is held up): the reply must be delivered, and storing the connection on it must not abort the process
// (a connection that was released does not allow weak references). Run in a child process, because the failure
// is an abort: the parent turns it into a FAIL line.
static void run_late_reply_in_child(void) {
	{ // start the service first, so the reply of the case below is not delayed by a cold start
		xpc_connection_t warm = make_connection(NULL);
		xpc_release(xpc_connection_send_message_with_reply_sync(warm, hello()));
		xpc_connection_cancel(warm);
		xpc_release(warm);
	}
	dispatch_queue_t target = dispatch_queue_create("reply-remote-connection.late.target", NULL);
	dispatch_queue_t replyq = dispatch_queue_create("reply-remote-connection.late.reply", NULL);
	dispatch_semaphore_t hold_reply = dispatch_semaphore_create(0), hold_target = dispatch_semaphore_create(0);
	dispatch_semaphore_t handled = dispatch_semaphore_create(0);
	__block int got_hello = 0;
	void* conn_id = NULL;
	__block xpc_connection_t reported = NULL;

	xpc_connection_t conn = xpc_connection_create_mach_service(TEST_SERVICE_NAME, target, 0);
	conn_id = (void*)conn;
	xpc_connection_set_event_handler(conn, ^(xpc_object_t event) { (void)event; });
	xpc_connection_resume(conn);
	dispatch_async(replyq, ^{ dispatch_semaphore_wait(hold_reply, DISPATCH_TIME_FOREVER); });
	xpc_connection_send_message_with_reply(conn, hello(), replyq, ^(xpc_object_t r) {
		void* pool = objc_autoreleasePoolPush();
		got_hello = is_hello_reply(r);
		reported = xpc_dictionary_get_remote_connection(r);
		objc_autoreleasePoolPop(pool);
		dispatch_semaphore_signal(handled);
	});
	usleep(1000000); // the reply arrives and waits behind the held reply queue (the hold below only protects a reply that already arrived)
	dispatch_async(target, ^{ dispatch_semaphore_wait(hold_target, DISPATCH_TIME_FOREVER); }); // keeps the connection from being torn down
	xpc_release(conn);
	usleep(100000);
	dispatch_semaphore_signal(hold_reply);
	int timed_out = dispatch_semaphore_wait(handled, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
	dispatch_semaphore_signal(hold_target);
	if (timed_out) {
		FAIL("late reply: the reply handler did not run within 10 s");
	} else if (!got_hello) {
		FAIL("late reply: the reply handler did not get the server's hello reply");
	} else if (reported != NULL && (void*)reported != conn_id) {
		FAIL("late reply: the reply reports a connection that is not the one it arrived on");
	} else {
		printf("PASS: reply handled after the last release of the connection\n");
	}
	usleep(300000); // let the held-up connection finish its teardown
}

// Documented: a dictionary created through xpc_dictionary_create_reply has a connection over which a reply message can
// be sent. The received message is stood in for by a dictionary with a send-once reply port and a remote connection
// (the private constructors), because delivering one needs a server process.
static void run_create_reply(void) {
	xpc_connection_t conn = make_connection(NULL);
	mach_port_t receive = MACH_PORT_NULL, once = MACH_PORT_NULL;
	mach_msg_type_name_t acquired = 0;
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &receive) != KERN_SUCCESS ||
	    mach_port_extract_right(mach_task_self(), receive, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &acquired) != KERN_SUCCESS) {
		FAIL("create_reply: could not make a send-once right");
		return;
	}
	xpc_object_t original = _xpc_dictionary_create_reply_with_port(once);
	_xpc_dictionary_set_remote_connection(original, conn);
	if (!xpc_dictionary_expects_reply(original)) {
		FAIL("create_reply: the stand-in message does not expect a reply");
		return;
	}
	xpc_object_t reply = xpc_dictionary_create_reply(original);
	if (reply == NULL) {
		FAIL("create_reply: no reply dictionary for a message that expects one");
	} else if (remote_of(reply) != conn) {
		FAIL("create_reply: the reply dictionary reports %p, expected the connection %p", (void*)remote_of(reply), (void*)conn);
	} else {
		printf("PASS: xpc_dictionary_create_reply keeps the remote connection\n");
	}
	if (xpc_dictionary_create_reply(original) != NULL) {
		FAIL("create_reply: a second reply dictionary was created for the same message");
	}
	if (reply) {
		xpc_release(reply);
	}
	xpc_release(original);
	mach_port_mod_refs(mach_task_self(), receive, MACH_PORT_RIGHT_RECEIVE, -1);
	xpc_connection_cancel(conn);
	xpc_release(conn);
}

static void run_late_reply(void) {
	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		FAIL("late reply: fork failed");
		return;
	}
	if (child == 0) {
		run_late_reply_in_child();
		_exit(failures ? 1 : 0);
	}
	int status = 0;
	if (waitpid(child, &status, 0) != child) {
		FAIL("late reply: waitpid failed");
	} else if (WIFSIGNALED(status)) {
		FAIL("late reply: the child process died with signal %d", WTERMSIG(status));
	} else if (WEXITSTATUS(status) != 0) {
		FAIL("late reply: the child process exited with status %d", WEXITSTATUS(status));
	}
}

// an optional argument selects one case, to run it in isolation
static int selected(const char* only, const char* name) {
	return only == NULL || strcmp(only, name) == 0;
}

int main(int argc, char** argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	const char* only = argc > 1 ? argv[1] : NULL;

	if (selected(only, "late")) {
		run_late_reply(); // first: it forks, before this process has any connection or queue
	}

	if (selected(only, "local")) {
		// documented: a dictionary that was not received from a connection has no remote connection
		xpc_object_t local = xpc_dictionary_create(NULL, NULL, 0);
		if (remote_of(local) != NULL) {
			FAIL("a locally created dictionary reports a remote connection");
		} else {
			printf("PASS: local dictionary has no remote connection\n");
		}
		xpc_release(local);
	}
	if (selected(only, "async")) {
		run_async("async reply, serial reply queue", dispatch_queue_create("reply-remote-connection.reply", NULL));
		run_async("async reply, NULL reply queue", NULL);
		run_async("async reply, global concurrent queue", dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
	}
	if (selected(only, "sync")) {
		run_sync();
	}
	if (selected(only, "weak")) {
		run_weak("weak, async reply", 0);
		run_weak("weak, sync reply", 1);
	}
	if (selected(only, "error")) {
		run_error();
	}
	if (selected(only, "create-reply")) {
		run_create_reply();
	}
	return failures ? 1 : 0;
}
