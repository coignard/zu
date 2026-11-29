/**************************************************************************
 *   crypto.c  --  This file is part of zu.                               *
 *                                                                        *
 *   Copyright (C) 2026 René Coignard                                     *
 *                                                                        *
 *   zu is free software: you can redistribute it and/or modify           *
 *   it under the terms of the GNU General Public License as published    *
 *   by the Free Software Foundation, either version 3 of the License,    *
 *   or (at your option) any later version.                               *
 *                                                                        *
 *   zu is distributed in the hope that it will be useful,                *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty          *
 *   of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.              *
 *   See the GNU General Public License for more details.                 *
 *                                                                        *
 *   You should have received a copy of the GNU General Public License    *
 *   along with this program.  If not, see https://gnu.org/licenses/.     *
 *                                                                        *
 **************************************************************************/

#include "prototypes.h"

#include <argon2.h>
#include <errno.h>
#include <sodium.h>
#include <string.h>
#include <unistd.h>

/* The lanes of Argon2id for a new password, as in RFC 9106, section 4.  A file
 * may have fewer, as these do not lessen the work for guessing a password. */
#define LANES  4

#define MEMORY_AT  2
#define PASSES_AT  6
#define LANES_AT   10
#define SALT_AT    14
#define SALT_SIZE  16
#define NONCE_AT   (SALT_AT + SALT_SIZE)
#define KEY_SIZE   crypto_aead_xchacha20poly1305_ietf_KEYBYTES
#define TAG_SIZE   crypto_aead_xchacha20poly1305_ietf_ABYTES

/* What every header starts with: magic byte and format version. */
static const unsigned char preamble[2] = { 47, 1 };

typedef struct {
	int fd;
	size_t length, position;
	unsigned char *text;
	char *buffer;
} reader;

typedef struct {
	int fd, spare;
	bool *touched;
	int failure;
	const unsigned char *key;
	size_t length, room;
	unsigned char *data;
} writer;

bool is_encrypted(int fd)
{
	unsigned char start[2];

	return (pread(fd, start, 2, 0) == 2 && memcmp(start, preamble, 2) == 0);
}

static uint32_t number_at(const unsigned char *place)
{
	return place[0] | place[1] << 8 | place[2] << 16 | (uint32_t)place[3] << 24;
}

static void put_number(unsigned char *place, uint32_t number)
{
	place[0] = number;
	place[1] = number >> 8;
	place[2] = number >> 16;
	place[3] = number >> 24;
}

bool has_valid_header(const unsigned char *data, size_t length)
{
	uint32_t memory, passes, lanes;

	if (length < HEADER_SIZE + TAG_SIZE || memcmp(data, preamble, 2) != 0)
		return FALSE;

	memory = number_at(data + MEMORY_AT);
	passes = number_at(data + PASSES_AT);
	lanes = number_at(data + LANES_AT);

	return (memory >= LEAST_MEMORY * 1024 && memory <= MOST_MEMORY * 1024 &&
			passes >= LEAST_PASSES && passes <= MOST_PASSES && lanes >= 1 && lanes <= 64);
}

void make_header(unsigned char *header)
{
	memcpy(header, preamble, 2);
	put_number(header + MEMORY_AT, argon_memory * 1024);
	put_number(header + PASSES_AT, argon_passes);
	put_number(header + LANES_AT, LANES);
	randombytes_buf(header + SALT_AT, SALT_SIZE);
}

unsigned char *derive_key(const char *password, const unsigned char *header)
{
	unsigned char *key = sodium_malloc(KEY_SIZE);

	if (key == NULL || argon2id_hash_raw(number_at(header + PASSES_AT), number_at(header + MEMORY_AT),
				number_at(header + LANES_AT), password, strlen(password),
				header + SALT_AT, SALT_SIZE, key, KEY_SIZE) != ARGON2_OK) {
		sodium_free(key);
		return NULL;
	}

	return key;
}

static ssize_t give_plaintext(void *cookie, char *buffer, size_t size)
{
	reader *source = cookie;

	if (size > source->length - source->position)
		size = source->length - source->position;

	memcpy(buffer, source->text + source->position, size);
	source->position += size;

	return size;
}

static ssize_t take_plaintext(void *cookie, const char *buffer, size_t size)
{
	writer *sink = cookie;

	if (sink->failure == 0 && sink->room - sink->length < size + TAG_SIZE) {
		size_t room = 2 * (sink->length + size + TAG_SIZE);
		unsigned char *data = sodium_malloc(room);

		if (data == NULL)
			sink->failure = ENOMEM;
		else {
			memcpy(data, sink->data, sink->length);
			sodium_free(sink->data);
			sink->data = data;
			sink->room = room;
		}
	}

	if (sink->failure != 0) {
		errno = sink->failure;
		return 0;
	}

	memcpy(sink->data + sink->length, buffer, size);
	sink->length += size;

	return size;
}

static int forget_plaintext(void *cookie)
{
	reader *source = cookie;
	int result = close(source->fd);

	sodium_free(source->text);
	sodium_free(source->buffer);
	free(source);

	return result;
}

static int write_all(int fd, const unsigned char *data, size_t length, bool *touched)
{
	while (length > 0) {
		ssize_t written = write(fd, data, length);

		if (written < 0 && errno == EINTR)
			continue;
		else if (written <= 0)
			return (written == 0) ? EIO : errno;

		*touched = TRUE;
		data += written;
		length -= written;
	}

	return 0;
}

static int encrypt_and_write(void *cookie)
{
	writer *sink = cookie;
	unsigned char *head = sink->data;
	size_t length = sink->length + TAG_SIZE;
	int errnumber = sink->failure;
	bool wrote_some;
	struct stat info;

	if (errnumber == 0) {
		randombytes_buf(head + NONCE_AT, crypto_aead_xchacha20poly1305_ietf_NPUBBYTES);

		crypto_aead_xchacha20poly1305_ietf_encrypt(head + HEADER_SIZE, NULL, head + HEADER_SIZE,
				sink->length - HEADER_SIZE, head, HEADER_SIZE, NULL, head + NONCE_AT, sink->key);
	}

	if (sink->spare >= 0) {
		if (errnumber == 0)
			errnumber = write_all(sink->spare, head, length, &wrote_some);
		if (errnumber == 0 && fsync(sink->spare) < 0)
			errnumber = errno;
		if (close(sink->spare) < 0 && errnumber == 0)
			errnumber = errno;
	}

	if (errnumber == 0)
		errnumber = write_all(sink->fd, head, length, sink->touched);

	if (errnumber == 0 && (fstat(sink->fd, &info) < 0 || (S_ISREG(info.st_mode) &&
				(ftruncate(sink->fd, length) < 0 || fsync(sink->fd) < 0))))
		errnumber = errno;

	if (close(sink->fd) < 0 && errnumber == 0)
		errnumber = errno;

	sodium_free(sink->data);
	free(sink);

	errno = errnumber;
	return (errnumber == 0) ? 0 : EOF;
}

#ifdef HAVE_FOPENCOOKIE
static FILE *cookie_stream(void *cookie, bool reading, int (*closer)(void *))
{
	cookie_io_functions_t functions = { reading ? give_plaintext : NULL,
										reading ? NULL : take_plaintext, NULL, closer };

	return fopencookie(cookie, reading ? "r" : "w", functions);
}
#else
static int give_some(void *cookie, char *buffer, int size)
{
	return give_plaintext(cookie, buffer, size);
}

static int take_some(void *cookie, const char *buffer, int size)
{
	return take_plaintext(cookie, buffer, size);
}

static FILE *cookie_stream(void *cookie, bool reading, int (*closer)(void *))
{
	return funopen(cookie, reading ? give_some : NULL, reading ? NULL : take_some, NULL, closer);
}
#endif

FILE *decrypted_stream(int fd, const unsigned char *data, size_t length, const unsigned char *key)
{
	reader *source = nmalloc(sizeof(reader));
	FILE *stream;

	source->length = length - HEADER_SIZE - TAG_SIZE;
	source->text = sodium_malloc(source->length);
	source->buffer = sodium_malloc(BUFSIZ);

	if (source->text == NULL || source->buffer == NULL)
		die(_("Zu is out of memory!\n"));

	if (crypto_aead_xchacha20poly1305_ietf_decrypt(source->text, NULL, NULL, data + HEADER_SIZE,
				length - HEADER_SIZE, data, HEADER_SIZE, data + NONCE_AT, key) != 0) {
		sodium_free(source->text);
		sodium_free(source->buffer);
		free(source);
		return NULL;
	}

	source->fd = fd;
	source->position = 0;

	stream = cookie_stream(source, TRUE, forget_plaintext);

	if (stream == NULL)
		die(_("Zu is out of memory!\n"));

	setvbuf(stream, source->buffer, _IOFBF, BUFSIZ);

	return stream;
}

FILE *encrypting_stream(int fd, int spare, bool *touched, const unsigned char *key,
		const unsigned char *header, size_t size)
{
	writer *sink = nmalloc(sizeof(writer));
	FILE *stream;

	sink->fd = fd;
	sink->spare = spare;
	sink->touched = touched;
	sink->failure = 0;
	sink->key = key;
	sink->length = HEADER_SIZE;
	sink->room = HEADER_SIZE + size + TAG_SIZE;
	sink->data = (size < SIZE_MAX - HEADER_SIZE - TAG_SIZE) ? sodium_malloc(sink->room) : NULL;

	if (sink->data == NULL || (stream = cookie_stream(sink, FALSE, encrypt_and_write)) == NULL) {
		sodium_free(sink->data);
		free(sink);
		errno = ENOMEM;
		return NULL;
	}

	memcpy(sink->data, header, HEADER_SIZE);
	setvbuf(stream, NULL, _IONBF, 0);

	return stream;
}
