#pragma once

// MQTT-SN message types used by the tick generator and the HFT kernel
#define MQTTSN_PUBLISH 0x0C
#define MQTTSN_FLAGS 0x61
#define MQTTSN_HDR_LEN 7
#define MQTTSN_MAX_LEN 120
// each message sits in a 128 byte slot, send time stored at byte 120
#define SLOT_BYTES 128
#define SLOT_TS_OFFSET 120

// start / end of stream
#define MQTTSN_CONNECT 0x04
#define MQTTSN_DISCONNECT 0x18
#define MQTTSN_CONNECT_FLAGS 0x04
#define MQTTSN_PROTOCOL_ID 0x01

// protobuf Quote inside a PUBLISH: every field is length-delimited (wire type 2)
#define PB_WIRE_LENGTH_DELIMITED 2
#define QUOTE_FIELD_TIMESTAMP 2
#define QUOTE_FIELD_ASK 3
#define QUOTE_FIELD_BID 4
// inside an ask / bid
#define SIDE_FIELD_PRICE 1
#define SIDE_FIELD_SIZE 2

// order sent back to the tick generator: one 32 byte datagram, first byte 'O'
#define ORDER_TYPE 0x4F
#define ORDER_BYTES 32
#define SIDE_BUY 1
#define SIDE_SELL 2
