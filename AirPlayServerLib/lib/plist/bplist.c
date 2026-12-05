/*
 * bplist.c
 * Binary plist implementation
 *
 * Copyright (c) 2011-2017 Nikias Bassen, All Rights Reserved.
 * Copyright (c) 2008-2010 Jonathan Beck, All Rights Reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

/* Modified for AirPlayServer: builds with MSVC (no GCC extensions, all
 * multi-byte values read and written byte by byte), and the parser limits
 * nesting depth and the number of nodes it creates. */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "plist/plist.h"
#include "plist.h"
#include "hashtable.h"
#include "bytearray.h"
#include "ptrarray.h"

#include "node.h"

/* Magic marker and size. */
#define BPLIST_MAGIC            ((uint8_t*)"bplist")
#define BPLIST_MAGIC_SIZE       6

#define BPLIST_VERSION          ((uint8_t*)"00")
#define BPLIST_VERSION_SIZE     2

/* unused[6], offset_size, ref_size, num_objects, root_object_index,
 * offset_table_offset; the 64-bit fields are big-endian. */
#define BPLIST_TRAILER_SIZE     32

/* AirPlay control messages nest five or six levels deep and hold well under
 * two hundred nodes. */
#define BPLIST_MAX_DEPTH        32
#define BPLIST_MAX_NODES        16384

enum
{
    BPLIST_NULL = 0x00,
    BPLIST_FALSE = 0x08,
    BPLIST_TRUE = 0x09,
    BPLIST_FILL = 0x0F,			/* will be used for length grabbing */
    BPLIST_UINT = 0x10,
    BPLIST_REAL = 0x20,
    BPLIST_DATE = 0x30,
    BPLIST_DATA = 0x40,
    BPLIST_STRING = 0x50,
    BPLIST_UNICODE = 0x60,
    BPLIST_UNK_0x70 = 0x70,
    BPLIST_UID = 0x80,
    BPLIST_ARRAY = 0xA0,
    BPLIST_SET = 0xC0,
    BPLIST_DICT = 0xD0,
    BPLIST_MASK = 0xF0
};

/* Reads a big-endian unsigned integer of size bytes; only the low 64 bits of
 * a wider one are kept. */
static uint64_t read_be(const char *data, uint64_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint64_t value = 0;
    uint64_t i;

    if (size > 8) {
        bytes += size - 8;
        size = 8;
    }
    for (i = 0; i < size; i++) {
        value = (value << 8) | bytes[i];
    }
    return value;
}

static void write_be(uint8_t *out, uint64_t value, int size)
{
    int i;
    for (i = size - 1; i >= 0; i--) {
        out[i] = (uint8_t)value;
        value >>= 8;
    }
}

#define get_needed_bytes(x) \
		( ((uint64_t)x) < (1ULL << 8) ? 1 : \
		( ((uint64_t)x) < (1ULL << 16) ? 2 : \
		( ((uint64_t)x) < (1ULL << 24) ? 3 : \
		( ((uint64_t)x) < (1ULL << 32) ? 4 : 8))))

#define get_real_bytes(x) (x == (float) x ? sizeof(float) : sizeof(double))

struct bplist_data {
    const char* data;
    uint64_t size;
    uint64_t num_objects;
    uint8_t ref_size;
    uint8_t offset_size;
    const char* offset_table;
    uint32_t level;
    uint32_t nodes;
    uint32_t used_indexes[BPLIST_MAX_DEPTH];
};

static plist_t parse_bin_node_at_index(struct bplist_data *bplist, uint32_t node_index);

static plist_t new_node(plist_data_t data)
{
    plist_t node = node_create(NULL, data);
    if (!node) {
        plist_free_data(data);
    }
    return node;
}

static plist_t parse_uint_node(const char **bnode, uint8_t size)
{
    plist_data_t data;

    if (size > 4) {
        return NULL;
    }
    data = plist_new_plist_data();
    if (!data) {
        return NULL;
    }
    size = 1 << size;			// make length less misleading
    data->length = size == 16 ? 16 : sizeof(uint64_t);
    data->intval = read_be(*bnode, size);

    (*bnode) += size;
    data->type = PLIST_UINT;

    return new_node(data);
}

static plist_t parse_real_node(const char **bnode, uint8_t size)
{
    plist_data_t data;

    if (size != 2 && size != 3) {
        return NULL;
    }
    data = plist_new_plist_data();
    if (!data) {
        return NULL;
    }
    if (size == 2) {
        uint32_t bits = (uint32_t)read_be(*bnode, 4);
        float value;
        memcpy(&value, &bits, sizeof(value));
        data->realval = value;
    } else {
        uint64_t bits = read_be(*bnode, 8);
        memcpy(&data->realval, &bits, sizeof(bits));
    }
    data->type = PLIST_REAL;
    data->length = sizeof(double);

    return new_node(data);
}

static plist_t parse_date_node(const char **bnode, uint8_t size)
{
    plist_t node = parse_real_node(bnode, size);
    plist_data_t data = plist_get_data(node);

    if (data) {
        data->type = PLIST_DATE;
    }
    return node;
}

static plist_t parse_string_node(const char **bnode, uint64_t size)
{
    plist_data_t data = plist_new_plist_data();

    if (!data) {
        return NULL;
    }
    data->type = PLIST_STRING;
    data->strval = (char *) malloc(sizeof(char) * (size + 1));
    if (!data->strval) {
        plist_free_data(data);
        return NULL;
    }
    memcpy(data->strval, *bnode, size);
    data->strval[size] = '\0';
    data->length = strlen(data->strval);

    return new_node(data);
}

/* Converts len big-endian UTF-16 code units. Unpaired surrogates are skipped. */
static char *plist_utf16be_to_utf8(const char *unistr, uint64_t len, uint64_t *items_written)
{
	const uint8_t *bytes = (const uint8_t *)unistr;
	char *outbuf;
	uint64_t p = 0;
	uint64_t i = 0;
	uint16_t wc;
	uint32_t w = 0;
	int read_lead_surrogate = 0;

	if (len >= SIZE_MAX / 4) {
		return NULL;
	}
	outbuf = (char*)malloc((size_t)(4*(len+1)));
	if (!outbuf) {
		return NULL;
	}

	while (i < len) {
		wc = (uint16_t)((bytes[2*i] << 8) | bytes[2*i+1]);
		i++;
		if (wc >= 0xD800 && wc <= 0xDBFF) {
			read_lead_surrogate = 1;
			w = 0x010000 + ((wc & 0x3FF) << 10);
		} else if (wc >= 0xDC00 && wc <= 0xDFFF) {
			if (read_lead_surrogate) {
				read_lead_surrogate = 0;
				w = w | (wc & 0x3FF);
				outbuf[p++] = (char)(0xF0 + ((w >> 18) & 0x7));
				outbuf[p++] = (char)(0x80 + ((w >> 12) & 0x3F));
				outbuf[p++] = (char)(0x80 + ((w >> 6) & 0x3F));
				outbuf[p++] = (char)(0x80 + (w & 0x3F));
			}
		} else {
			read_lead_surrogate = 0;
			if (wc >= 0x800) {
				outbuf[p++] = (char)(0xE0 + ((wc >> 12) & 0xF));
				outbuf[p++] = (char)(0x80 + ((wc >> 6) & 0x3F));
				outbuf[p++] = (char)(0x80 + (wc & 0x3F));
			} else if (wc >= 0x80) {
				outbuf[p++] = (char)(0xC0 + ((wc >> 6) & 0x1F));
				outbuf[p++] = (char)(0x80 + (wc & 0x3F));
			} else {
				outbuf[p++] = (char)(wc & 0x7F);
			}
		}
	}
	*items_written = p;
	outbuf[p] = 0;

	return outbuf;
}

static plist_t parse_unicode_node(const char **bnode, uint64_t size)
{
    plist_data_t data = plist_new_plist_data();
    uint64_t items_written = 0;

    if (!data) {
        return NULL;
    }
    data->type = PLIST_STRING;
    data->strval = plist_utf16be_to_utf8(*bnode, size, &items_written);
    if (!data->strval) {
        plist_free_data(data);
        return NULL;
    }
    /* A string value ends at its first NUL for every getter. */
    data->length = strlen(data->strval);
    return new_node(data);
}

static plist_t parse_data_node(const char **bnode, uint64_t size)
{
    plist_data_t data = plist_new_plist_data();

    if (!data) {
        return NULL;
    }
    data->type = PLIST_DATA;
    data->length = size;
    data->buff = (uint8_t *) malloc(size ? (size_t)size : 1);
    if (!data->buff) {
        plist_free_data(data);
        return NULL;
    }
    memcpy(data->buff, *bnode, (size_t)size);

    return new_node(data);
}

static plist_t parse_dict_node(struct bplist_data *bplist, const char** bnode, uint64_t size)
{
    uint64_t j;
    uint64_t index1, index2;
    plist_data_t data;
    const char *index1_ptr = NULL;
    const char *index2_ptr = NULL;
    plist_t node;

    /* All key and value references must lie inside the object area. */
    if (size > (uint64_t)(bplist->offset_table - *bnode) / ((uint64_t)bplist->ref_size * 2)) {
        return NULL;
    }
    data = plist_new_plist_data();
    if (!data) {
        return NULL;
    }
    data->type = PLIST_DICT;
    data->length = size;

    node = new_node(data);
    if (!node) {
        return NULL;
    }

    for (j = 0; j < size; j++) {
        plist_t key;
        plist_t val;

        index1_ptr = (*bnode) + j * bplist->ref_size;
        index2_ptr = (*bnode) + (j + size) * bplist->ref_size;

        index1 = read_be(index1_ptr, bplist->ref_size);
        index2 = read_be(index2_ptr, bplist->ref_size);

        if (index1 >= bplist->num_objects || index2 >= bplist->num_objects) {
            plist_free(node);
            return NULL;
        }

        /* process key node */
        key = parse_bin_node_at_index(bplist, (uint32_t)index1);
        if (!key) {
            plist_free(node);
            return NULL;
        }

        if (plist_get_data(key)->type != PLIST_STRING || !plist_get_data(key)->strval) {
            plist_free(key);
            plist_free(node);
            return NULL;
        }

        /* enforce key type */
        plist_get_data(key)->type = PLIST_KEY;

        /* process value node */
        val = parse_bin_node_at_index(bplist, (uint32_t)index2);
        if (!val) {
            plist_free(key);
            plist_free(node);
            return NULL;
        }

        if (node_attach(node, key) < 0) {
            plist_free(key);
            plist_free(val);
            plist_free(node);
            return NULL;
        }
        if (node_attach(node, val) < 0) {
            plist_free(val);
            plist_free(node);
            return NULL;
        }
    }

    return node;
}

static plist_t parse_array_node(struct bplist_data *bplist, const char** bnode, uint64_t size)
{
    uint64_t j;
    uint64_t index1;
    plist_data_t data;
    plist_t node;

    if (size > (uint64_t)(bplist->offset_table - *bnode) / bplist->ref_size) {
        return NULL;
    }
    data = plist_new_plist_data();
    if (!data) {
        return NULL;
    }
    data->type = PLIST_ARRAY;
    data->length = size;

    node = new_node(data);
    if (!node) {
        return NULL;
    }

    for (j = 0; j < size; j++) {
        plist_t val;

        index1 = read_be((*bnode) + j * bplist->ref_size, bplist->ref_size);

        if (index1 >= bplist->num_objects) {
            plist_free(node);
            return NULL;
        }

        /* process value node */
        val = parse_bin_node_at_index(bplist, (uint32_t)index1);
        if (!val) {
            plist_free(node);
            return NULL;
        }

        if (node_attach(node, val) < 0) {
            plist_free(val);
            plist_free(node);
            return NULL;
        }
    }

    return node;
}

static plist_t parse_uid_node(const char **bnode, uint8_t size)
{
    plist_data_t data = plist_new_plist_data();

    if (!data) {
        return NULL;
    }
    size = size + 1;
    data->intval = read_be(*bnode, size);
    if (data->intval > UINT32_MAX) {
        free(data);
        return NULL;
    }

    (*bnode) += size;
    data->type = PLIST_UID;
    data->length = sizeof(uint64_t);

    return new_node(data);
}

static plist_t parse_bool_node(char value)
{
    plist_data_t data = plist_new_plist_data();

    if (!data) {
        return NULL;
    }
    data->type = PLIST_BOOLEAN;
    data->boolval = value;
    data->length = 1;
    return new_node(data);
}

static plist_t parse_bin_node(struct bplist_data *bplist, const char** object)
{
    uint16_t type = 0;
    uint64_t size = 0;
    /* Bytes between the current position and the end of the object area. */
    uint64_t available;

    if (!object)
        return NULL;

    type = (**object) & BPLIST_MASK;
    size = (**object) & BPLIST_FILL;
    (*object)++;

    if (size == BPLIST_FILL) {
        switch (type) {
        case BPLIST_DATA:
        case BPLIST_STRING:
        case BPLIST_UNICODE:
        case BPLIST_ARRAY:
        case BPLIST_SET:
        case BPLIST_DICT:
        {
            uint16_t next_size;
            if (*object >= bplist->offset_table || (**object & BPLIST_MASK) != BPLIST_UINT) {
                return NULL;
            }
            next_size = **object & BPLIST_FILL;
            (*object)++;
            if (next_size > 3 || (uint64_t)(bplist->offset_table - *object) < (1ULL << next_size)) {
                return NULL;
            }
            next_size = 1 << next_size;
            size = read_be(*object, next_size);
            (*object) += next_size;
            break;
        }
        default:
            break;
        }
    }

    available = (uint64_t)(bplist->offset_table - *object);

    switch (type)
    {

    case BPLIST_NULL:
        switch (size)
        {

        case BPLIST_TRUE:
            return parse_bool_node(TRUE);

        case BPLIST_FALSE:
            return parse_bool_node(FALSE);

        case BPLIST_NULL:
        default:
            return NULL;
        }

    case BPLIST_UINT:
        if (size > 4 || (1ULL << size) > available) {
            return NULL;
        }
        return parse_uint_node(object, (uint8_t)size);

    case BPLIST_REAL:
        if (size > 3 || (1ULL << size) > available) {
            return NULL;
        }
        return parse_real_node(object, (uint8_t)size);

    case BPLIST_DATE:
        if (3 != size || 8 > available) {
            return NULL;
        }
        return parse_date_node(object, (uint8_t)size);

    case BPLIST_DATA:
        if (size > available) {
            return NULL;
        }
        return parse_data_node(object, size);

    case BPLIST_STRING:
        if (size > available) {
            return NULL;
        }
        return parse_string_node(object, size);

    case BPLIST_UNICODE:
        if (size > available / 2) {
            return NULL;
        }
        return parse_unicode_node(object, size);

    case BPLIST_SET:
    case BPLIST_ARRAY:
        return parse_array_node(bplist, object, size);

    case BPLIST_UID:
        if (size + 1 > available) {
            return NULL;
        }
        return parse_uid_node(object, (uint8_t)size);

    case BPLIST_DICT:
        return parse_dict_node(bplist, object, size);

    default:
        return NULL;
    }
}

static plist_t parse_bin_node_at_index(struct bplist_data *bplist, uint32_t node_index)
{
    uint32_t i;
    uint64_t offset;
    const char* ptr = NULL;
    plist_t plist = NULL;

    if (node_index >= bplist->num_objects) {
        return NULL;
    }
    if (bplist->level >= BPLIST_MAX_DEPTH || bplist->nodes >= BPLIST_MAX_NODES) {
        return NULL;
    }

    offset = read_be(bplist->offset_table + (uint64_t)node_index * bplist->offset_size, bplist->offset_size);
    /* make sure the node offset is in a sane range */
    if (offset < BPLIST_MAGIC_SIZE + BPLIST_VERSION_SIZE ||
        offset >= (uint64_t)(bplist->offset_table - bplist->data)) {
        return NULL;
    }
    ptr = bplist->data + offset;

    /* an object that contains itself, directly or not, would never end */
    for (i = 0; i < bplist->level; i++) {
        if (bplist->used_indexes[i] == node_index) {
            return NULL;
        }
    }
    bplist->used_indexes[bplist->level] = node_index;

    /* finally parse node */
    bplist->nodes++;
    bplist->level++;
    plist = parse_bin_node(bplist, &ptr);
    bplist->level--;
    return plist;
}

PLIST_API void plist_from_bin(const char *plist_bin, uint32_t length, plist_t * plist)
{
    const char *trailer;
    uint8_t offset_size = 0;
    uint8_t ref_size = 0;
    uint64_t num_objects = 0;
    uint64_t root_object = 0;
    uint64_t offset_table_offset = 0;
    uint64_t trailer_offset;
    struct bplist_data bplist;

    if (!plist) {
        return;
    }
    *plist = NULL;

    //first check we have enough data
    if (!plist_bin || length < BPLIST_MAGIC_SIZE + BPLIST_VERSION_SIZE + BPLIST_TRAILER_SIZE) {
        return;
    }
    //check that plist_bin in actually a plist
    if (memcmp(plist_bin, BPLIST_MAGIC, BPLIST_MAGIC_SIZE) != 0) {
        return;
    }
    //check for known version
    if (memcmp(plist_bin + BPLIST_MAGIC_SIZE, BPLIST_VERSION, BPLIST_VERSION_SIZE) != 0) {
        return;
    }

    //now parse trailer
    trailer_offset = (uint64_t)length - BPLIST_TRAILER_SIZE;
    trailer = plist_bin + trailer_offset;

    offset_size = (uint8_t)trailer[6];
    ref_size = (uint8_t)trailer[7];
    num_objects = read_be(trailer + 8, 8);
    root_object = read_be(trailer + 16, 8);
    offset_table_offset = read_be(trailer + 24, 8);

    if (num_objects == 0 || root_object >= num_objects) {
        return;
    }
    if (offset_size == 0 || offset_size > 8 || ref_size == 0 || ref_size > 8) {
        return;
    }
    if (offset_table_offset < BPLIST_MAGIC_SIZE + BPLIST_VERSION_SIZE || offset_table_offset >= trailer_offset) {
        return;
    }
    /* the whole offset table must fit in front of the trailer */
    if (num_objects > (trailer_offset - offset_table_offset) / offset_size) {
        return;
    }

    memset(&bplist, 0, sizeof(bplist));
    bplist.data = plist_bin;
    bplist.size = length;
    bplist.num_objects = num_objects;
    bplist.ref_size = ref_size;
    bplist.offset_size = offset_size;
    bplist.offset_table = plist_bin + offset_table_offset;

    *plist = parse_bin_node_at_index(&bplist, (uint32_t)root_object);
}

static unsigned int plist_data_hash(const void* key)
{
    plist_data_t data = plist_get_data((plist_t) key);

    unsigned int hash = data->type;
    unsigned int i = 0;

    char *buff = NULL;
    unsigned int size = 0;

    switch (data->type)
    {
    case PLIST_BOOLEAN:
    case PLIST_UINT:
    case PLIST_REAL:
    case PLIST_DATE:
    case PLIST_UID:
        buff = (char *) &data->intval;	//works also for real as we use an union
        size = 8;
        break;
    case PLIST_KEY:
    case PLIST_STRING:
        buff = data->strval;
        size = (unsigned int)data->length;
        break;
    case PLIST_DATA:
    case PLIST_ARRAY:
    case PLIST_DICT:
        //for these types only hash pointer
        buff = (char *) &key;
        size = sizeof(const void*);
        break;
    default:
        break;
    }

    // now perform hash using djb2 hashing algorithm
    // see: http://www.cse.yorku.ca/~oz/hash.html
    hash += 5381;
    for (i = 0; i < size; buff++, i++) {
        hash = ((hash << 5) + hash) + *buff;
    }

    return hash;
}

struct serialize_s
{
    ptrarray_t* objects;
    hashtable_t* ref_table;
    int failed;
};

static void serialize_plist(node_t* node, void* data)
{
    uint64_t *index_val = NULL;
    struct serialize_s *ser = (struct serialize_s *) data;
    uint64_t current_index = ser->objects->len;
    node_t *ch;

    //first check that node is not yet in objects
    void* val = hash_table_lookup(ser->ref_table, node);
    if (val)
    {
        //data is already in table
        return;
    }
    //insert new ref
    index_val = (uint64_t *) malloc(sizeof(uint64_t));
    if (!index_val) {
        ser->failed = 1;
        return;
    }
    *index_val = current_index;
    hash_table_insert(ser->ref_table, node, index_val);
    if (hash_table_lookup(ser->ref_table, node) != index_val) {
        free(index_val);
        ser->failed = 1;
        return;
    }

    //now append current node to object array
    ptr_array_add(ser->objects, node);
    if (ser->objects->len != current_index + 1) {
        ser->failed = 1;
        return;
    }

    //now recurse on children
    for (ch = node_first_child(node); ch; ch = node_next_sibling(ch)) {
        serialize_plist(ch, data);
    }
}

#define Log2(x) (x == 8 ? 3 : (x == 4 ? 2 : (x == 2 ? 1 : 0)))

static void append_be(bytearray_t * bplist, uint64_t val, int size)
{
    uint8_t buff[8];
    write_be(buff, val, size);
    byte_array_append(bplist, buff, size);
}

static void write_int(bytearray_t * bplist, uint64_t val)
{
    int size = get_needed_bytes(val);
    uint8_t sz;
    //do not write 3bytes int node
    if (size == 3)
        size++;
    sz = BPLIST_UINT | Log2(size);

    byte_array_append(bplist, &sz, 1);
    append_be(bplist, val, size);
}

static void write_uint(bytearray_t * bplist, uint64_t val)
{
    uint8_t sz = BPLIST_UINT | 4;

    byte_array_append(bplist, &sz, 1);
    append_be(bplist, 0, 8);
    append_be(bplist, val, 8);
}

static void write_real(bytearray_t * bplist, double val)
{
    int size = get_real_bytes(val);	//cheat to know used space
    uint8_t marker = BPLIST_REAL | Log2(size);

    byte_array_append(bplist, &marker, 1);
    if (size == sizeof(float)) {
        float floatval = (float)val;
        uint32_t bits;
        memcpy(&bits, &floatval, sizeof(bits));
        append_be(bplist, bits, 4);
    } else {
        uint64_t bits;
        memcpy(&bits, &val, sizeof(bits));
        append_be(bplist, bits, 8);
    }
}

static void write_date(bytearray_t * bplist, double val)
{
    uint8_t marker = BPLIST_DATE | 3;
    uint64_t bits;

    memcpy(&bits, &val, sizeof(bits));
    byte_array_append(bplist, &marker, 1);
    append_be(bplist, bits, 8);
}

static void write_raw_data(bytearray_t * bplist, uint8_t mark, uint8_t * val, uint64_t size)
{
    uint8_t marker = mark | (size < 15 ? size : 0xf);
    byte_array_append(bplist, &marker, sizeof(uint8_t));
    if (size >= 15) {
        write_int(bplist, size);
    }
    if (BPLIST_UNICODE==mark) size <<= 1;
    byte_array_append(bplist, val, size);
}

static void write_data(bytearray_t * bplist, uint8_t * val, uint64_t size)
{
    write_raw_data(bplist, BPLIST_DATA, val, size);
}

static void write_string(bytearray_t * bplist, char *val, uint64_t size)
{
    write_raw_data(bplist, BPLIST_STRING, (uint8_t *) val, size);
}

/* Returns big-endian UTF-16 as bytes; items_written counts code units. */
static uint8_t *plist_utf8_to_utf16be(char *unistr, long size, long *items_written)
{
	uint8_t *outbuf;
	long p = 0;
	long i = 0;

	unsigned char c0;
	unsigned char c1;
	unsigned char c2;
	unsigned char c3;

	uint32_t w;

	outbuf = (uint8_t*)malloc(((size*2)+1)*sizeof(uint16_t));
	if (!outbuf) {
		*items_written = 0;
		return NULL;
	}

	while (i < size) {
		c0 = unistr[i];
		c1 = (i < size-1) ? unistr[i+1] : 0;
		c2 = (i < size-2) ? unistr[i+2] : 0;
		c3 = (i < size-3) ? unistr[i+3] : 0;
		if ((c0 >= 0xF0) && (i < size-3) && (c1 >= 0x80) && (c2 >= 0x80) && (c3 >= 0x80)) {
			// 4 byte sequence.  Need to generate UTF-16 surrogate pair
			w = ((((c0 & 7) << 18) + ((c1 & 0x3F) << 12) + ((c2 & 0x3F) << 6) + (c3 & 0x3F)) & 0x1FFFFF) - 0x010000;
			write_be(outbuf + 2*p, 0xD800 + (w >> 10), 2);
			p++;
			write_be(outbuf + 2*p, 0xDC00 + (w & 0x3FF), 2);
			p++;
			i+=4;
		} else if ((c0 >= 0xE0) && (i < size-2) && (c1 >= 0x80) && (c2 >= 0x80)) {
			// 3 byte sequence
			write_be(outbuf + 2*p, ((c2 & 0x3F) + ((c1 & 3) << 6)) + (((c1 >> 2) & 15) << 8) + ((c0 & 15) << 12), 2);
			p++;
			i+=3;
		} else if ((c0 >= 0xC0) && (i < size-1) && (c1 >= 0x80)) {
			// 2 byte sequence
			write_be(outbuf + 2*p, ((c1 & 0x3F) + ((c0 & 3) << 6)) + (((c0 >> 2) & 7) << 8), 2);
			p++;
			i+=2;
		} else if (c0 < 0x80) {
			// 1 byte sequence
			write_be(outbuf + 2*p, c0, 2);
			p++;
			i+=1;
		} else {
			// invalid character
			break;
		}
	}
	*items_written = p;

	return outbuf;
}

static void write_unicode(bytearray_t * bplist, char *val, uint64_t size)
{
    long items_written = 0;
    uint8_t *unicodestr = plist_utf8_to_utf16be(val, (long)size, &items_written);

    write_raw_data(bplist, BPLIST_UNICODE, unicodestr, items_written);
    free(unicodestr);
}

static void write_reference(bytearray_t * bplist, hashtable_t* ref_table, node_t* node, uint8_t ref_size)
{
    const uint64_t *index = (const uint64_t *) hash_table_lookup(ref_table, node);
    append_be(bplist, index ? *index : 0, ref_size);
}

static void write_array(bytearray_t * bplist, node_t* node, hashtable_t* ref_table, uint8_t ref_size)
{
    node_t* cur = NULL;
    uint64_t i = 0;

    uint64_t size = node_n_children(node);
    uint8_t marker = BPLIST_ARRAY | (size < 15 ? size : 0xf);
    byte_array_append(bplist, &marker, sizeof(uint8_t));
    if (size >= 15) {
        write_int(bplist, size);
    }

    for (i = 0, cur = node_first_child(node); cur && i < size; cur = node_next_sibling(cur), i++) {
        write_reference(bplist, ref_table, cur, ref_size);
    }
}

static void write_dict(bytearray_t * bplist, node_t* node, hashtable_t* ref_table, uint8_t ref_size)
{
    node_t* cur = NULL;
    uint64_t i = 0;

    uint64_t size = node_n_children(node) / 2;
    uint8_t marker = BPLIST_DICT | (size < 15 ? size : 0xf);
    byte_array_append(bplist, &marker, sizeof(uint8_t));
    if (size >= 15) {
        write_int(bplist, size);
    }

    for (i = 0, cur = node_first_child(node); cur && i < size; cur = node_next_sibling(node_next_sibling(cur)), i++) {
        write_reference(bplist, ref_table, cur, ref_size);
    }

    for (i = 0, cur = node_first_child(node); cur && i < size; cur = node_next_sibling(node_next_sibling(cur)), i++) {
        write_reference(bplist, ref_table, cur->next, ref_size);
    }
}

static void write_uid(bytearray_t * bplist, uint64_t val)
{
    int size;
    uint8_t sz;

    val = (uint32_t)val;
    size = get_needed_bytes(val);
    //do not write 3bytes int node
    if (size == 3)
        size++;
    sz = BPLIST_UID | (size-1); // yes, this is what Apple does...

    byte_array_append(bplist, &sz, 1);
    append_be(bplist, val, size);
}

static int is_ascii_string(char* s, uint64_t len)
{
  uint64_t i;
  for(i = 0; i < len; i++)
  {
      if ( (unsigned char)s[i] >= 0x80 )
      {
          return 0;
      }
  }
  return 1;
}

PLIST_API void plist_to_bin(plist_t plist, char **plist_bin, uint32_t * length)
{
    ptrarray_t* objects = NULL;
    hashtable_t* ref_table = NULL;
    struct serialize_s ser_s;
    uint8_t offset_size = 0;
    uint8_t ref_size = 0;
    uint64_t num_objects = 0;
    uint64_t offset_table_index = 0;
    bytearray_t *bplist_buff = NULL;
    uint64_t i = 0;
    uint64_t *offsets = NULL;
    uint8_t trailer[BPLIST_TRAILER_SIZE];
    size_t req = 0;

    //check for valid input
    if (!plist || !plist_bin || *plist_bin || !length)
        return;

    //list of objects
    objects = ptr_array_new(4096);
    //hashtable to write only once same nodes
    ref_table = hash_table_new(plist_data_hash, plist_data_compare, free);
    if (!objects || !ref_table) {
        ptr_array_free(objects);
        hash_table_destroy(ref_table);
        return;
    }

    //serialize plist
    ser_s.objects = objects;
    ser_s.ref_table = ref_table;
    ser_s.failed = 0;
    serialize_plist(plist, &ser_s);

    //now stream to output buffer
    num_objects = objects->len;
    ref_size = get_needed_bytes(num_objects);

    //figure out the storage size required
    for (i = 0; i < num_objects; i++)
    {
        node_t* node = ptr_array_index(objects, i);
        plist_data_t data = plist_get_data(node);
        uint64_t size;
        uint8_t bsize;
        switch (data->type)
        {
        case PLIST_BOOLEAN:
            req += 1;
            break;
        case PLIST_KEY:
        case PLIST_STRING:
            req += 1;
            if (data->length >= 15) {
                bsize = get_needed_bytes(data->length);
                if (bsize == 3) bsize = 4;
                req += 1;
                req += bsize;
            }
            if ( is_ascii_string(data->strval, data->length) )
            {
                req += data->length;
            }
            else
            {
                req += data->length * 2;
            }
            break;
        case PLIST_REAL:
            size = get_real_bytes(data->realval);
            req += 1;
            req += size;
            break;
        case PLIST_DATE:
            req += 9;
            break;
        case PLIST_ARRAY:
            size = node_n_children(node);
            req += 1;
            if (size >= 15) {
                bsize = get_needed_bytes(size);
                if (bsize == 3) bsize = 4;
                req += 1;
                req += bsize;
            }
            req += size * ref_size;
            break;
        case PLIST_DICT:
            size = node_n_children(node) / 2;
            req += 1;
            if (size >= 15) {
                bsize = get_needed_bytes(size);
                if (bsize == 3) bsize = 4;
                req += 1;
                req += bsize;
            }
            req += size * 2 * ref_size;
            break;
        default:
            size = data->length;
            req += 1;
            if (size >= 15) {
                bsize = get_needed_bytes(size);
                if (bsize == 3) bsize = 4;
                req += 1;
                req += bsize;
            }
            req += data->length;
            break;
        }
    }
    // add size of magic
    req += BPLIST_MAGIC_SIZE;
    req += BPLIST_VERSION_SIZE;
    // add size of offset table
    req += get_needed_bytes(req) * num_objects;
    // add size of trailer
    req += BPLIST_TRAILER_SIZE;

    //setup a dynamic bytes array to store bplist in
    bplist_buff = byte_array_new(req);
    offsets = (uint64_t *) malloc((num_objects ? num_objects : 1) * sizeof(uint64_t));
    if (ser_s.failed || !bplist_buff || !offsets) {
        free(offsets);
        byte_array_free(bplist_buff);
        ptr_array_free(objects);
        hash_table_destroy(ref_table);
        return;
    }

    //set magic number and version
    byte_array_append(bplist_buff, BPLIST_MAGIC, BPLIST_MAGIC_SIZE);
    byte_array_append(bplist_buff, BPLIST_VERSION, BPLIST_VERSION_SIZE);

    //write objects and table
    for (i = 0; i < num_objects; i++)
    {

        plist_data_t data = plist_get_data(ptr_array_index(objects, i));
        offsets[i] = bplist_buff->len;

        switch (data->type)
        {
        case PLIST_BOOLEAN:
        {
            uint8_t marker = data->boolval ? BPLIST_TRUE : BPLIST_FALSE;
            byte_array_append(bplist_buff, &marker, sizeof(uint8_t));
            break;
        }

        case PLIST_UINT:
            if (data->length == 16) {
                write_uint(bplist_buff, data->intval);
            } else {
                write_int(bplist_buff, data->intval);
            }
            break;

        case PLIST_REAL:
            write_real(bplist_buff, data->realval);
            break;

        case PLIST_KEY:
        case PLIST_STRING:
            if ( is_ascii_string(data->strval, data->length) )
            {
                write_string(bplist_buff, data->strval, data->length);
            }
            else
            {
                write_unicode(bplist_buff, data->strval, data->length);
            }
            break;
        case PLIST_DATA:
            write_data(bplist_buff, data->buff, data->length);
            break;
        case PLIST_ARRAY:
            write_array(bplist_buff, ptr_array_index(objects, i), ref_table, ref_size);
            break;
        case PLIST_DICT:
            write_dict(bplist_buff, ptr_array_index(objects, i), ref_table, ref_size);
            break;
        case PLIST_DATE:
            write_date(bplist_buff, data->realval);
            break;
        case PLIST_UID:
            write_uid(bplist_buff, data->intval);
            break;
        default:
            break;
        }
    }

    //free intermediate objects
    ptr_array_free(objects);
    hash_table_destroy(ref_table);

    //write offsets
    offset_size = get_needed_bytes(bplist_buff->len);
    offset_table_index = bplist_buff->len;
    for (i = 0; i < num_objects; i++) {
        append_be(bplist_buff, offsets[i], offset_size);
    }
    free(offsets);

    //setup trailer; the root object is the first one
    memset(trailer, 0, sizeof(trailer));
    trailer[6] = offset_size;
    trailer[7] = ref_size;
    write_be(trailer + 8, num_objects, 8);
    write_be(trailer + 16, 0, 8);
    write_be(trailer + 24, offset_table_index, 8);

    byte_array_append(bplist_buff, trailer, sizeof(trailer));

    if (bplist_buff->failed || bplist_buff->len > UINT32_MAX) {
        byte_array_free(bplist_buff);
        return;
    }

    //set output buffer and size
    *plist_bin = bplist_buff->data;
    *length = (uint32_t)bplist_buff->len;

    bplist_buff->data = NULL; // make sure we don't free the output buffer
    byte_array_free(bplist_buff);
}
