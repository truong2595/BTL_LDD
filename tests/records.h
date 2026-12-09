#ifndef SBPIPE_RECORDS_H
#define SBPIPE_RECORDS_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

enum { RECORD_SIZE = 64, WRITERS = 4, READERS = 4 };
#define RECORD_LIMIT (UINT32_C(1) << 25)

static void make_record(unsigned char record[RECORD_SIZE], uint32_t writer,
			uint32_t sequence)
{
	uint32_t state = sequence ^ ((writer + 1) * UINT32_C(2654435761));
	size_t i;

	memcpy(record, &writer, sizeof(writer));
	memcpy(record + sizeof(writer), &sequence, sizeof(sequence));
	for (i = sizeof(writer) + sizeof(sequence); i < RECORD_SIZE; i++) {
		state = state * UINT32_C(1664525) + UINT32_C(1013904223);
		record[i] = (unsigned char)(state >> 24);
	}
}

static bool valid_record(const unsigned char record[RECORD_SIZE],
			 uint32_t *writer, uint32_t *sequence)
{
	unsigned char expected[RECORD_SIZE];

	memcpy(writer, record, sizeof(*writer));
	memcpy(sequence, record + sizeof(*writer), sizeof(*sequence));
	if (*writer >= WRITERS || *sequence >= RECORD_LIMIT)
		return false;
	make_record(expected, *writer, *sequence);
	return memcmp(record, expected, RECORD_SIZE) == 0;
}

static bool mark_record(atomic_uint_least64_t *seen, uint32_t sequence)
{
	uint64_t mask = UINT64_C(1) << (sequence % 64);

	return !(atomic_fetch_or_explicit(&seen[sequence / 64], mask,
					memory_order_relaxed) & mask);
}

static bool complete_records(const atomic_uint_least64_t *seen, uint32_t sent)
{
	uint32_t i;
	uint64_t tail = (UINT64_C(1) << (sent % 64)) - 1;

	for (i = 0; i < sent / 64; i++) {
		if (atomic_load_explicit(&seen[i], memory_order_relaxed) != UINT64_MAX)
			return false;
	}
	return !tail || atomic_load_explicit(&seen[i], memory_order_relaxed) == tail;
}

#endif
