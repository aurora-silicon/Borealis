CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Wpedantic

.PHONY: all test clean

all: test_agx_cmdstream test_agx_channel_publish test_agx_publication_coordinator test_agx_transport_commit test_agx_event_drain test_agx_event_completion test_agx_queue test_agx_queue_backing test_agx_queue_memory test_agx_buffer_backing test_agx_buffer_growth test_agx_buffer_slot test_agx_event_backing test_agx_submit_plan test_agx_compute_work test_agx_render_work test_agx_heap test_agx_heap_set test_agx_submission_memory test_agx_submission_bindings test_agx_submission_materialize test_agx_submission_ring test_agx_submission_ring_publish test_agx_submission_retirement test_agx_submission_arm test_agx_submission_owner test_agx_completion_fifo test_agx_vm_heap test_agx_queue_tpc test_agx_notifier_threshold

test_agx_cmdstream: agx_cmdstream.c test_agx_cmdstream.c agx_cmdstream.h
	$(CC) $(CFLAGS) agx_cmdstream.c test_agx_cmdstream.c -o $@

test_agx_channel_publish: agx_cmdstream.c agx_channel_publish.c test_agx_channel_publish.c agx_channel_publish.h agx_cmdstream.h agx_queue.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_channel_publish.c test_agx_channel_publish.c -o $@

test_agx_publication_coordinator: agx_cmdstream.c agx_queue.c agx_submission_owner.c agx_submission_ring_publish.c agx_channel_publish.c agx_transport_commit.c agx_publication_coordinator.c test_agx_publication_coordinator.c agx_publication_coordinator.h agx_transport_commit.h ../../../AppleRtkit/AppleAscCore.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_queue.c agx_submission_owner.c agx_submission_ring_publish.c agx_channel_publish.c agx_transport_commit.c agx_publication_coordinator.c test_agx_publication_coordinator.c -o $@

test_agx_transport_commit: agx_cmdstream.c agx_transport_commit.c test_agx_transport_commit.c agx_transport_commit.h agx_cmdstream.h ../../../AppleRtkit/AppleAscCore.h ../../../AppleRtkit/AppleRtkitRuntimeCore.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_transport_commit.c test_agx_transport_commit.c -o $@

test_agx_event_drain: agx_cmdstream.c agx_event_drain.c test_agx_event_drain.c agx_event_drain.h agx_cmdstream.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_event_drain.c test_agx_event_drain.c -o $@

test_agx_event_completion: agx_cmdstream.c agx_queue.c agx_submission_arm.c agx_submission_owner.c agx_event_drain.c agx_event_completion.c ../kmd-syncobj-core/kmd_syncobj.c test_agx_event_completion.c agx_event_completion.h agx_event_drain.h agx_submission_owner.h agx_queue.h ../kmd-syncobj-core/kmd_syncobj.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_queue.c agx_submission_arm.c agx_submission_owner.c agx_event_drain.c agx_event_completion.c ../kmd-syncobj-core/kmd_syncobj.c test_agx_event_completion.c -o $@

test_agx_queue: agx_cmdstream.c agx_queue.c test_agx_queue.c agx_cmdstream.h agx_queue.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_queue.c test_agx_queue.c -o $@

test_agx_notifier_threshold: agx_notifier_threshold.c test_agx_notifier_threshold.c agx_notifier_threshold.h agx_queue_backing.h
	$(CC) $(CFLAGS) agx_notifier_threshold.c test_agx_notifier_threshold.c -o $@

test_agx_queue_backing: agx_queue_backing.c test_agx_queue_backing.c agx_queue_backing.h
	$(CC) $(CFLAGS) agx_queue_backing.c test_agx_queue_backing.c -o $@

test_agx_queue_memory: agx_queue_memory.c test_agx_queue_memory.c agx_queue_memory.h agx_queue_backing.h agx_heap_set.h agx_vm_heap.h
	$(CC) $(CFLAGS) agx_queue_memory.c test_agx_queue_memory.c -o $@

test_agx_buffer_backing: agx_buffer_backing.c test_agx_buffer_backing.c agx_buffer_backing.h agx_queue_memory.h agx_queue_backing.h
	$(CC) $(CFLAGS) agx_buffer_backing.c test_agx_buffer_backing.c -o $@

test_agx_buffer_growth: agx_buffer_growth.c test_agx_buffer_growth.c agx_buffer_growth.h agx_buffer_backing.h agx_queue_memory.h
	$(CC) $(CFLAGS) agx_buffer_growth.c test_agx_buffer_growth.c -o $@

test_agx_buffer_slot: agx_buffer_slot.c test_agx_buffer_slot.c agx_buffer_slot.h
	$(CC) $(CFLAGS) agx_buffer_slot.c test_agx_buffer_slot.c -o $@

test_agx_event_backing: agx_event_backing.c test_agx_event_backing.c agx_event_backing.h
	$(CC) $(CFLAGS) agx_event_backing.c test_agx_event_backing.c -o $@

test_agx_submit_plan: agx_submit_plan.c test_agx_submit_plan.c agx_submit_plan.h ../kmd-uapi-core/kmd_uapi.h
	$(CC) $(CFLAGS) agx_submit_plan.c test_agx_submit_plan.c -o $@

test_agx_compute_work: agx_compute_work.c test_agx_compute_work.c agx_compute_work.h agx_submit_plan.h ../kmd-uapi-core/kmd_uapi.h
	$(CC) $(CFLAGS) agx_compute_work.c test_agx_compute_work.c -o $@

test_agx_render_work: agx_render_work.c test_agx_render_work.c agx_render_work.h agx_submit_plan.h ../kmd-uapi-core/kmd_uapi.h
	$(CC) $(CFLAGS) agx_render_work.c test_agx_render_work.c -o $@

test_agx_heap: agx_heap.c test_agx_heap.c agx_heap.h
	$(CC) $(CFLAGS) agx_heap.c test_agx_heap.c -o $@

test_agx_heap_set: agx_heap.c agx_heap_set.c test_agx_heap_set.c agx_heap.h agx_heap_set.h
	$(CC) $(CFLAGS) agx_heap.c agx_heap_set.c test_agx_heap_set.c -o $@

test_agx_submission_memory: agx_submission_memory.c agx_compute_work.c agx_render_work.c test_agx_submission_memory.c agx_submission_memory.h agx_compute_work.h agx_render_work.h agx_heap_set.h
	$(CC) $(CFLAGS) agx_submission_memory.c agx_compute_work.c agx_render_work.c test_agx_submission_memory.c -o $@

test_agx_submission_bindings: agx_submission_bindings.c agx_submission_memory.c agx_compute_work.c agx_render_work.c test_agx_submission_bindings.c agx_submission_bindings.h agx_submission_memory.h
	$(CC) $(CFLAGS) agx_submission_bindings.c agx_submission_memory.c agx_compute_work.c agx_render_work.c test_agx_submission_bindings.c -o $@

test_agx_submission_materialize: agx_submission_materialize.c agx_submission_bindings.c agx_submission_memory.c agx_submit_plan.c agx_compute_work.c agx_render_work.c agx_cmdstream.c agx_event_backing.c test_agx_submission_materialize.c agx_submission_materialize.h
	$(CC) $(CFLAGS) agx_submission_materialize.c agx_submission_bindings.c agx_submission_memory.c agx_submit_plan.c agx_compute_work.c agx_render_work.c agx_cmdstream.c agx_event_backing.c test_agx_submission_materialize.c -o $@

test_agx_submission_ring: agx_submission_ring.c test_agx_submission_ring.c agx_submission_ring.h agx_submission_materialize.h agx_queue_backing.h agx_queue.h
	$(CC) $(CFLAGS) agx_submission_ring.c test_agx_submission_ring.c -o $@

test_agx_submission_ring_publish: agx_submission_ring_publish.c test_agx_submission_ring_publish.c agx_submission_ring_publish.h agx_submission_ring.h agx_queue_backing.h
	$(CC) $(CFLAGS) agx_submission_ring_publish.c test_agx_submission_ring_publish.c -o $@

test_agx_submission_retirement: agx_submission_retirement.c test_agx_submission_retirement.c agx_submission_retirement.h agx_heap_set.h agx_vm_heap.h agx_submission_memory.h
	$(CC) $(CFLAGS) agx_submission_retirement.c test_agx_submission_retirement.c -o $@

test_agx_submission_arm: agx_cmdstream.c agx_queue.c agx_submission_arm.c ../kmd-syncobj-core/kmd_syncobj.c test_agx_submission_arm.c agx_submission_arm.h agx_queue.h ../kmd-syncobj-core/kmd_syncobj.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_queue.c agx_submission_arm.c ../kmd-syncobj-core/kmd_syncobj.c test_agx_submission_arm.c -o $@

test_agx_submission_owner: agx_cmdstream.c agx_queue.c agx_submission_arm.c agx_submission_owner.c ../kmd-syncobj-core/kmd_syncobj.c test_agx_submission_owner.c agx_submission_owner.h agx_submission_arm.h agx_queue.h ../kmd-syncobj-core/kmd_syncobj.h
	$(CC) $(CFLAGS) agx_cmdstream.c agx_queue.c agx_submission_arm.c agx_submission_owner.c ../kmd-syncobj-core/kmd_syncobj.c test_agx_submission_owner.c -o $@

test_agx_completion_fifo: agx_completion_fifo.c test_agx_completion_fifo.c agx_completion_fifo.h agx_submission_owner.h
	$(CC) $(CFLAGS) agx_completion_fifo.c test_agx_completion_fifo.c -o $@

test_agx_vm_heap: agx_heap.c agx_vm_heap.c test_agx_vm_heap.c agx_heap.h agx_vm_heap.h
	$(CC) $(CFLAGS) agx_heap.c agx_vm_heap.c test_agx_vm_heap.c -o $@

test_agx_queue_tpc: agx_heap.c agx_vm_heap.c agx_queue_tpc.c test_agx_queue_tpc.c agx_heap.h agx_vm_heap.h agx_queue_tpc.h
	$(CC) $(CFLAGS) agx_heap.c agx_vm_heap.c agx_queue_tpc.c test_agx_queue_tpc.c -o $@

test: test_agx_notifier_threshold test_agx_cmdstream test_agx_channel_publish test_agx_publication_coordinator test_agx_transport_commit test_agx_event_drain test_agx_event_completion test_agx_queue test_agx_queue_backing test_agx_queue_memory test_agx_buffer_backing test_agx_buffer_growth test_agx_buffer_slot test_agx_event_backing test_agx_submit_plan test_agx_compute_work test_agx_render_work test_agx_heap test_agx_heap_set test_agx_submission_memory test_agx_submission_bindings test_agx_submission_materialize test_agx_submission_ring test_agx_submission_ring_publish test_agx_submission_retirement test_agx_submission_arm test_agx_submission_owner test_agx_completion_fifo test_agx_vm_heap test_agx_queue_tpc
	./test_agx_notifier_threshold
	./test_agx_cmdstream
	./test_agx_channel_publish
	./test_agx_publication_coordinator
	./test_agx_transport_commit
	./test_agx_event_drain
	./test_agx_event_completion
	./test_agx_queue
	./test_agx_queue_backing
	./test_agx_queue_memory
	./test_agx_buffer_backing
	./test_agx_buffer_growth
	./test_agx_buffer_slot
	./test_agx_event_backing
	./test_agx_submit_plan
	./test_agx_compute_work
	./test_agx_render_work
	./test_agx_heap
	./test_agx_heap_set
	./test_agx_submission_memory
	./test_agx_submission_bindings
	./test_agx_submission_materialize
	./test_agx_submission_ring
	./test_agx_submission_ring_publish
	./test_agx_submission_retirement
	./test_agx_submission_arm
	./test_agx_submission_owner
	./test_agx_completion_fifo
	./test_agx_vm_heap
	./test_agx_queue_tpc

clean:
	rm -f test_agx_cmdstream test_agx_channel_publish test_agx_publication_coordinator test_agx_transport_commit test_agx_event_drain test_agx_event_completion test_agx_queue test_agx_queue_backing test_agx_queue_memory test_agx_buffer_backing test_agx_buffer_growth test_agx_buffer_slot test_agx_event_backing test_agx_submit_plan test_agx_compute_work test_agx_render_work test_agx_heap test_agx_heap_set test_agx_submission_memory test_agx_submission_bindings test_agx_submission_materialize test_agx_submission_ring test_agx_submission_ring_publish test_agx_submission_retirement test_agx_submission_arm test_agx_submission_owner test_agx_completion_fifo test_agx_vm_heap test_agx_queue_tpc
