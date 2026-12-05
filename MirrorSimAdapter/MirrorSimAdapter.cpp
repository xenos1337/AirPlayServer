#include <Windows.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <algorithm>
#include <thread>
#include <vector>

#include "Airplay2Head.h"

namespace {

constexpr unsigned int kRaopPort = 5001;
constexpr unsigned int kAirPlayPort = 7001;
constexpr unsigned int kDefaultFrameDurationUs = 16667;
constexpr unsigned int kMinFrameDurationUs = 8000;
constexpr unsigned int kMaxFrameDurationUs = 50000;
constexpr unsigned int kMaxAccessUnitBytes = 8 * 1024 * 1024;
constexpr unsigned int kMaxAudioFrameBytes = 1024 * 1024;
constexpr float kMaxVideoDimension = 16384.0f;
constexpr size_t kMaxQueuedVideoFrames = 120;
constexpr size_t kMaxQueuedVideoBytes = 64 * 1024 * 1024;
constexpr size_t kMaxQueuedAudioFrames = 12;
constexpr size_t kMaxCombinedAudioFrames = 4;
constexpr size_t kMaxCombinedAudioBytes = 64 * 1024;
constexpr size_t kMaxQueuedBestEffortBytes = 256 * 1024;
constexpr size_t kMaxCommandLineBytes = 1024 * 1024;
constexpr unsigned int kMaxJsonDepth = 32;
constexpr unsigned long long kInvalidAudioDiagnosticIntervalMs = 5000;
constexpr unsigned long long kMirrorStateDiagnosticIntervalMs = 2000;
constexpr unsigned int kNativeLogEventBurst = 10;
constexpr unsigned long long kNativeLogEventIntervalMs = 5000;
constexpr unsigned int kOutputFlushTimeoutMs = 1000;

// Events that carry the current value of something. Each has a slot, and a
// newer event replaces one of the same slot that has not been written yet.
constexpr int kVideoGeometrySlot = 1;
constexpr int kSenderStateSlot = 2;
constexpr int kVolumeSlot = 3;

struct Utf8Sequence {
	size_t length = 1;
	bool valid = false;
	unsigned int codePoint = 0;
};

// Reads the UTF-8 sequence that starts at data; available is at least 1. An
// ill-formed one (overlong form, surrogate, above U+10FFFF, truncated, stray
// continuation byte) is returned as invalid with the length of its well-formed
// start, so a caller can replace it and go on with the next byte.
Utf8Sequence readUtf8Sequence(const unsigned char* data, size_t available)
{
	Utf8Sequence sequence;
	const unsigned char lead = data[0];
	if (lead < 0x80)
	{
		sequence.valid = true;
		sequence.codePoint = lead;
		return sequence;
	}

	size_t length = 0;
	unsigned char lowest = 0x80;
	unsigned char highest = 0xBF;
	if (lead >= 0xC2 && lead <= 0xDF)
	{
		length = 2;
		sequence.codePoint = lead & 0x1F;
	}
	else if (lead >= 0xE0 && lead <= 0xEF)
	{
		length = 3;
		sequence.codePoint = lead & 0x0F;
		// E0 80..9F would be an overlong form, ED A0..BF a surrogate.
		if (lead == 0xE0)
		{
			lowest = 0xA0;
		}
		else if (lead == 0xED)
		{
			highest = 0x9F;
		}
	}
	else if (lead >= 0xF0 && lead <= 0xF4)
	{
		length = 4;
		sequence.codePoint = lead & 0x07;
		// F0 80..8F would be an overlong form, F4 90..BF above U+10FFFF.
		if (lead == 0xF0)
		{
			lowest = 0x90;
		}
		else if (lead == 0xF4)
		{
			highest = 0x8F;
		}
	}
	else
	{
		return sequence;
	}

	for (size_t index = 1; index < length; ++index)
	{
		if (index >= available || data[index] < lowest || data[index] > highest)
		{
			sequence.length = index;
			return sequence;
		}
		sequence.codePoint = (sequence.codePoint << 6) | (data[index] & 0x3F);
		lowest = 0x80;
		highest = 0xBF;
	}

	sequence.length = length;
	sequence.valid = true;
	return sequence;
}

void appendUtf8(std::string& text, unsigned int codePoint)
{
	if (codePoint < 0x80)
	{
		text += static_cast<char>(codePoint);
	}
	else if (codePoint < 0x800)
	{
		text += static_cast<char>(0xC0 | (codePoint >> 6));
		text += static_cast<char>(0x80 | (codePoint & 0x3F));
	}
	else if (codePoint < 0x10000)
	{
		text += static_cast<char>(0xE0 | (codePoint >> 12));
		text += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
		text += static_cast<char>(0x80 | (codePoint & 0x3F));
	}
	else
	{
		text += static_cast<char>(0xF0 | (codePoint >> 18));
		text += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
		text += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
		text += static_cast<char>(0x80 | (codePoint & 0x3F));
	}
}

// Every string that goes into an event passes through here: the result is
// valid UTF-8 and stays on one line whatever a sender put into a name.
std::string jsonEscape(const std::string& value)
{
	static const char hexDigits[] = "0123456789abcdef";
	const unsigned char* data = reinterpret_cast<const unsigned char*>(value.data());
	std::string escaped;
	escaped.reserve(value.size() + 8);

	for (size_t index = 0; index < value.size();)
	{
		const Utf8Sequence sequence = readUtf8Sequence(data + index, value.size() - index);
		const unsigned int codePoint = sequence.codePoint;
		if (!sequence.valid)
		{
			// U+FFFD REPLACEMENT CHARACTER
			escaped += "\xEF\xBF\xBD";
			index += sequence.length;
			continue;
		}

		switch (codePoint)
		{
		case '\\':
			escaped += "\\\\";
			break;
		case '"':
			escaped += "\\\"";
			break;
		case '\n':
			escaped += "\\n";
			break;
		case '\r':
			escaped += "\\r";
			break;
		case '\t':
			escaped += "\\t";
			break;
		default:
			// Control characters, and the two separators that some line
			// readers also take for the end of a line.
			if (codePoint < 0x20 || (codePoint >= 0x7F && codePoint <= 0x9F)
				|| codePoint == 0x2028 || codePoint == 0x2029)
			{
				escaped += "\\u";
				for (int shift = 12; shift >= 0; shift -= 4)
				{
					escaped += hexDigits[(codePoint >> shift) & 0xF];
				}
			}
			else
			{
				escaped.append(value, index, sequence.length);
			}
			break;
		}
		index += sequence.length;
	}

	return escaped;
}

std::string base64Encode(const unsigned char* data, size_t length)
{
	static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string encoded;
	encoded.reserve(((length + 2) / 3) * 4);

	for (size_t index = 0; index < length; index += 3)
	{
		const unsigned int octet_a = data[index];
		const unsigned int octet_b = index + 1 < length ? data[index + 1] : 0;
		const unsigned int octet_c = index + 2 < length ? data[index + 2] : 0;
		const unsigned int triple = (octet_a << 16) | (octet_b << 8) | octet_c;

		encoded.push_back(alphabet[(triple >> 18) & 0x3F]);
		encoded.push_back(alphabet[(triple >> 12) & 0x3F]);
		encoded.push_back(index + 1 < length ? alphabet[(triple >> 6) & 0x3F] : '=');
		encoded.push_back(index + 2 < length ? alphabet[triple & 0x3F] : '=');
	}

	return encoded;
}

enum class JsonKind {
	Null,
	String,
	StringArray,
	Other,
};

struct JsonMember {
	std::string key;
	JsonKind kind = JsonKind::Other;
	std::string text;
	std::vector<std::string> items;
};

// Parses one command line: a JSON object whose members are read at its top
// level only. Strings and arrays of strings are kept for the commands; every
// other value only has to be well-formed. Anything else fails as a whole.
class JsonCommandParser
{
public:
	explicit JsonCommandParser(const std::string& text)
		: m_data(reinterpret_cast<const unsigned char*>(text.data()))
		, m_size(text.size())
		, m_position(0)
	{
	}

	bool parse(std::vector<JsonMember>& members)
	{
		// Some writers begin their output with a byte order mark.
		if (m_size >= 3 && m_data[0] == 0xEF && m_data[1] == 0xBB && m_data[2] == 0xBF)
		{
			m_position = 3;
		}

		skipWhitespace();
		if (!parseObject(&members, 0))
		{
			return false;
		}

		skipWhitespace();
		return m_position == m_size;
	}

private:
	bool peek(char expected) const
	{
		return m_position < m_size && m_data[m_position] == static_cast<unsigned char>(expected);
	}

	bool consume(char expected)
	{
		if (!peek(expected))
		{
			return false;
		}
		m_position += 1;
		return true;
	}

	bool consumeLiteral(const char* literal)
	{
		const size_t length = strlen(literal);
		if (m_size - m_position < length || memcmp(m_data + m_position, literal, length) != 0)
		{
			return false;
		}
		m_position += length;
		return true;
	}

	void skipWhitespace()
	{
		while (peek(' ') || peek('\t') || peek('\n') || peek('\r'))
		{
			m_position += 1;
		}
	}

	// members is only given for the command object itself.
	bool parseObject(std::vector<JsonMember>* members, unsigned int depth)
	{
		if (depth >= kMaxJsonDepth || !consume('{'))
		{
			return false;
		}

		skipWhitespace();
		if (consume('}'))
		{
			return true;
		}

		do
		{
			JsonMember member;
			skipWhitespace();
			if (!parseString(member.key))
			{
				return false;
			}
			skipWhitespace();
			if (!consume(':') || !parseValue(members ? &member : nullptr, depth + 1))
			{
				return false;
			}
			if (members)
			{
				// A repeated key would leave it open which value counts.
				for (const JsonMember& existing : *members)
				{
					if (existing.key == member.key)
					{
						return false;
					}
				}
				members->push_back(std::move(member));
			}
			skipWhitespace();
		} while (consume(','));

		return consume('}');
	}

	// member is only given for a value of the command object, which is kept.
	bool parseValue(JsonMember* member, unsigned int depth)
	{
		skipWhitespace();
		if (peek('"'))
		{
			std::string text;
			if (!parseString(text))
			{
				return false;
			}
			if (member)
			{
				member->kind = JsonKind::String;
				member->text = std::move(text);
			}
			return true;
		}
		if (peek('['))
		{
			return parseArray(member, depth);
		}
		if (peek('{'))
		{
			return parseObject(nullptr, depth);
		}
		if (peek('n'))
		{
			if (!consumeLiteral("null"))
			{
				return false;
			}
			if (member)
			{
				member->kind = JsonKind::Null;
			}
			return true;
		}
		if (peek('t'))
		{
			return consumeLiteral("true");
		}
		if (peek('f'))
		{
			return consumeLiteral("false");
		}
		return parseNumber();
	}

	bool parseArray(JsonMember* member, unsigned int depth)
	{
		if (depth >= kMaxJsonDepth || !consume('['))
		{
			return false;
		}

		std::vector<std::string> items;
		bool onlyStrings = true;
		skipWhitespace();
		if (!consume(']'))
		{
			do
			{
				skipWhitespace();
				if (peek('"'))
				{
					std::string item;
					if (!parseString(item))
					{
						return false;
					}
					if (member)
					{
						items.push_back(std::move(item));
					}
				}
				else
				{
					onlyStrings = false;
					if (!parseValue(nullptr, depth + 1))
					{
						return false;
					}
				}
				skipWhitespace();
			} while (consume(','));

			if (!consume(']'))
			{
				return false;
			}
		}

		if (member && onlyStrings)
		{
			member->kind = JsonKind::StringArray;
			member->items = std::move(items);
		}
		return true;
	}

	bool parseString(std::string& text)
	{
		if (!consume('"'))
		{
			return false;
		}

		while (m_position < m_size)
		{
			const unsigned char ch = m_data[m_position];
			if (ch == '"')
			{
				m_position += 1;
				return true;
			}
			if (ch < 0x20)
			{
				return false;
			}
			if (ch == '\\')
			{
				m_position += 1;
				if (!parseEscape(text))
				{
					return false;
				}
				continue;
			}

			const Utf8Sequence sequence = readUtf8Sequence(m_data + m_position, m_size - m_position);
			if (!sequence.valid)
			{
				return false;
			}
			text.append(reinterpret_cast<const char*>(m_data + m_position), sequence.length);
			m_position += sequence.length;
		}

		return false;
	}

	bool parseEscape(std::string& text)
	{
		if (m_position >= m_size)
		{
			return false;
		}

		switch (m_data[m_position++])
		{
		case '"':
			text += '"';
			return true;
		case '\\':
			text += '\\';
			return true;
		case '/':
			text += '/';
			return true;
		case 'b':
			text += '\b';
			return true;
		case 'f':
			text += '\f';
			return true;
		case 'n':
			text += '\n';
			return true;
		case 'r':
			text += '\r';
			return true;
		case 't':
			text += '\t';
			return true;
		case 'u':
		{
			unsigned int codePoint = 0;
			if (!parseHex4(codePoint) || (codePoint >= 0xDC00 && codePoint <= 0xDFFF))
			{
				return false;
			}
			if (codePoint >= 0xD800 && codePoint <= 0xDBFF)
			{
				// A high surrogate only means something with its low half.
				unsigned int low = 0;
				if (!consume('\\') || !consume('u') || !parseHex4(low) || low < 0xDC00 || low > 0xDFFF)
				{
					return false;
				}
				codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
			}
			appendUtf8(text, codePoint);
			return true;
		}
		default:
			return false;
		}
	}

	bool parseHex4(unsigned int& value)
	{
		if (m_size - m_position < 4)
		{
			return false;
		}

		value = 0;
		for (int index = 0; index < 4; ++index)
		{
			const unsigned char ch = m_data[m_position++];
			unsigned int digit = 0;
			if (ch >= '0' && ch <= '9')
			{
				digit = ch - '0';
			}
			else if (ch >= 'a' && ch <= 'f')
			{
				digit = ch - 'a' + 10;
			}
			else if (ch >= 'A' && ch <= 'F')
			{
				digit = ch - 'A' + 10;
			}
			else
			{
				return false;
			}
			value = (value << 4) | digit;
		}
		return true;
	}

	bool parseDigits()
	{
		const size_t start = m_position;
		while (m_position < m_size && m_data[m_position] >= '0' && m_data[m_position] <= '9')
		{
			m_position += 1;
		}
		return m_position > start;
	}

	bool parseNumber()
	{
		consume('-');
		if (!consume('0') && !parseDigits())
		{
			return false;
		}
		if (consume('.') && !parseDigits())
		{
			return false;
		}
		if (consume('e') || consume('E'))
		{
			if (!consume('+'))
			{
				consume('-');
			}
			if (!parseDigits())
			{
				return false;
			}
		}
		return true;
	}

	const unsigned char* m_data;
	size_t m_size;
	size_t m_position;
};

const JsonMember* findMember(const std::vector<JsonMember>& members, const char* key)
{
	for (const JsonMember& member : members)
	{
		if (member.key == key)
		{
			return &member;
		}
	}
	return nullptr;
}

// A member that is absent or null leaves the default in place. One of another
// type than the command defines makes the whole command invalid.
bool readStringMember(const std::vector<JsonMember>& members, const char* key, std::string& value)
{
	const JsonMember* member = findMember(members, key);
	if (member == nullptr || member->kind == JsonKind::Null)
	{
		return true;
	}
	if (member->kind != JsonKind::String)
	{
		return false;
	}
	value = member->text;
	return true;
}

bool readStringArrayMember(const std::vector<JsonMember>& members, const char* key, std::vector<std::string>& values)
{
	const JsonMember* member = findMember(members, key);
	if (member == nullptr || member->kind == JsonKind::Null)
	{
		return true;
	}
	if (member->kind != JsonKind::StringArray)
	{
		return false;
	}
	values = member->items;
	return true;
}

bool containsInsensitive(const std::string& value, const std::string& needle)
{
	if (needle.empty() || value.size() < needle.size())
	{
		return false;
	}

	for (size_t index = 0; index + needle.size() <= value.size(); ++index)
	{
		bool matches = true;
		for (size_t offset = 0; offset < needle.size(); ++offset)
		{
			const unsigned char lhs = static_cast<unsigned char>(value[index + offset]);
			const unsigned char rhs = static_cast<unsigned char>(needle[offset]);
			if (std::tolower(lhs) != std::tolower(rhs))
			{
				matches = false;
				break;
			}
		}

		if (matches)
		{
			return true;
		}
	}

	return false;
}

// Picks the stderr prefix of a library log line, or nullptr for a line that
// is not forwarded. Log lines repeat text that senders choose, so this is the
// only thing their wording decides: no state and no event depends on it.
const char* diagnosticCategory(const std::string& message)
{
	static const char* const controlMarkers[] = {
		"handling request",
		"raop_handler_feedback",
		"raop_handler_record",
		"setup 1",
		"setup 2",
		"setup 3",
		"teardown",
		"control connection",
		"connection closed for socket",
		"disconnecting on software request",
		"error in parsing",
		"error in sending data",
		"unknown stream",
	};
	static const char* const transportMarkers[] = {
		"mirror data",
		"awaiting reconnect",
		"malformed h264",
		"mirror payload",
		"mirror video stream",
		"error in select",
		"error in accept",
	};

	if (containsInsensitive(message, "mirror timing"))
	{
		return "[native-timing]";
	}
	for (const char* marker : controlMarkers)
	{
		if (containsInsensitive(message, marker))
		{
			return "[native-control]";
		}
	}
	for (const char* marker : transportMarkers)
	{
		if (containsInsensitive(message, marker))
		{
			return "[native-transport]";
		}
	}
	return nullptr;
}

enum class SidecarCommandType {
	Unknown,
	StartSession,
	StopSession,
	ConfirmPairingTrust,
	CancelPairing,
	RequestKeyframe,
	Shutdown,
};

SidecarCommandType parseCommandType(const std::string& name)
{
	if (name == "start_session")
	{
		return SidecarCommandType::StartSession;
	}
	if (name == "stop_session")
	{
		return SidecarCommandType::StopSession;
	}
	if (name == "confirm_pairing_trust")
	{
		return SidecarCommandType::ConfirmPairingTrust;
	}
	if (name == "cancel_pairing")
	{
		return SidecarCommandType::CancelPairing;
	}
	if (name == "request_keyframe")
	{
		return SidecarCommandType::RequestKeyframe;
	}
	if (name == "shutdown")
	{
		return SidecarCommandType::Shutdown;
	}
	return SidecarCommandType::Unknown;
}

struct SidecarCommand {
	SidecarCommandType type = SidecarCommandType::Unknown;
	std::string sessionId;
	std::string streamId;
	std::string challengeId;
	std::string receiverName = "MirrorSim";
	std::vector<std::string> trustedDeviceIds;
	std::vector<std::string> blockedDeviceIds;
};

// Reads a whole command before anything acts on it, so that a line that is
// malformed, or has a member of the wrong type, changes nothing.
bool parseCommand(const std::string& line, SidecarCommand& command)
{
	std::vector<JsonMember> members;
	std::string name;
	if (!JsonCommandParser(line).parse(members) || !readStringMember(members, "name", name))
	{
		return false;
	}

	command.type = parseCommandType(name);
	switch (command.type)
	{
	case SidecarCommandType::StartSession:
		return readStringMember(members, "session_id", command.sessionId)
			&& readStringMember(members, "expected_stream_id", command.streamId)
			&& readStringMember(members, "receiver_name", command.receiverName)
			&& readStringArrayMember(members, "trusted_device_ids", command.trustedDeviceIds)
			&& readStringArrayMember(members, "blocked_device_ids", command.blockedDeviceIds);
	case SidecarCommandType::ConfirmPairingTrust:
	case SidecarCommandType::CancelPairing:
		return readStringMember(members, "session_id", command.sessionId)
			&& readStringMember(members, "challenge_id", command.challengeId);
	case SidecarCommandType::Unknown:
		return false;
	default:
		return true;
	}
}

bool isValidReceiverName(const std::string& name)
{
	if (name.empty() || name.size() > AIRPLAY_NAME_MAX_BYTES)
	{
		return false;
	}

	bool blank = true;
	for (const char ch : name)
	{
		const unsigned char value = static_cast<unsigned char>(ch);
		if (value < 0x20 || value == 0x7F)
		{
			return false;
		}
		if (value != ' ')
		{
			blank = false;
		}
	}
	return !blank;
}

// Geometry arrives as raw floats from the sender.
bool isPlausibleVideoDimension(float value)
{
	return std::isfinite(value) && value >= 1.0f && value <= kMaxVideoDimension;
}

// A sender that sent no name arrives as an empty string or as no string.
std::string senderNameOrDefault(const char* name)
{
	return name != nullptr && name[0] != '\0' ? name : "AirPlay sender";
}

struct AnnexBNalSummary {
	bool containsVcl = false;
	bool containsIdr = false;
	bool containsSps = false;
	bool containsPps = false;
};

AnnexBNalSummary inspectAnnexBNals(const unsigned char* data, size_t length)
{
	AnnexBNalSummary summary;
	for (size_t index = 0; index + 3 < length; ++index)
	{
		size_t nalOffset = 0;
		if (data[index] == 0 && data[index + 1] == 0 && data[index + 2] == 1)
		{
			nalOffset = index + 3;
		}
		else if (index + 4 < length && data[index] == 0 && data[index + 1] == 0
			&& data[index + 2] == 0 && data[index + 3] == 1)
		{
			nalOffset = index + 4;
		}

		if (nalOffset == 0 || nalOffset >= length)
		{
			continue;
		}

		const unsigned char nalType = data[nalOffset] & 0x1f;
		if (nalType >= 1 && nalType <= 5)
		{
			summary.containsVcl = true;
		}
		if (nalType == 5)
		{
			summary.containsIdr = true;
		}
		else if (nalType == 7)
		{
			summary.containsSps = true;
		}
		else if (nalType == 8)
		{
			summary.containsPps = true;
		}
	}
	return summary;
}

struct PairingCorrelation {
	std::string sessionId;
	std::string challengeId;
};

// Where the pairing that the current correlation stands for has got to.
enum class PairingStage {
	// No pairing is under way; the last one, if any, got its final event.
	Idle,
	// A sender started the handshake and nobody was asked yet.
	Handshake,
	// The request waits for confirm_pairing_trust or cancel_pairing.
	AwaitingTrust,
	// The request was allowed and its session has not started yet.
	Approved,
};

enum class ApprovalDecision {
	Waiting,
	Approved,
	Rejected,
};

// Lives on the stack of the thread that waits in approvePairingRequest().
struct PendingApproval {
	PairingCorrelation correlation;
	ApprovalDecision decision = ApprovalDecision::Waiting;
};

struct PendingAudioFrame {
	std::string streamId;
	unsigned long long pts = 0;
	unsigned int sampleRate = 0;
	unsigned short channels = 0;
	unsigned short bitsPerSample = 0;
	std::vector<unsigned char> payload;
};

struct PendingVideoAccessUnit {
	std::string streamId;
	unsigned int sampleIndex = 0;
	bool keyframe = false;
	bool codecConfig = false;
	unsigned long long pts = 0;
	unsigned long long dts = 0;
	unsigned int duration = 0;
	std::vector<unsigned char> payload;
};

// Lets a burst through and then one more per interval.
class RateLimiter
{
public:
	RateLimiter(unsigned int burst, unsigned long long intervalMs)
		: m_burst(burst)
		, m_intervalMs(intervalMs)
		, m_available(burst)
		, m_lastRefillTick(GetTickCount64())
	{
	}

	bool tryAcquire()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const unsigned long long now = GetTickCount64();
		const unsigned long long refills = (now - m_lastRefillTick) / m_intervalMs;
		if (refills > 0)
		{
			m_available = static_cast<unsigned int>((std::min)(
				static_cast<unsigned long long>(m_burst), m_available + refills));
			m_lastRefillTick += refills * m_intervalMs;
		}
		if (m_available == 0)
		{
			return false;
		}
		m_available -= 1;
		return true;
	}

private:
	std::mutex m_mutex;
	const unsigned int m_burst;
	const unsigned long long m_intervalMs;
	unsigned int m_available;
	unsigned long long m_lastRefillTick;
};

// Writes whole lines to a standard handle from a thread of its own, so nothing
// that produces a line waits for the process that reads the pipe. The receiver
// library calls back with its own locks held: a callback that blocked on a
// full pipe would stall the receiver and hang fgServerStop().
//
// Lines leave in the order they were queued, each with one WriteFile. What a
// slow reader can make the writer discard depends on how a line was queued:
//  - Guaranteed: never discarded. This is for what tells the consumer where
//    things stand: receiver_ready, session_started, stream_discontinuity,
//    pairing_state_changed once the consumer knows of the pairing, and every
//    receiver_error that answers a command or ends a pairing. There are only
//    a few of these per session, pairing request and command.
//  - Latest: the line carries the current value of something. A newer line of
//    the same slot replaces one that is still queued, so the value that is
//    current in the end always arrives: video_geometry_changed,
//    video_sender_state_changed, audio_volume_changed.
//  - BestEffort: discarded once kMaxQueuedBestEffortBytes of such lines wait:
//    receiver_error for library log lines, invalid access units and busy
//    pairing requests, the progress of a handshake nobody was asked about,
//    and everything on stderr.
// writeAndWait() is for a thread that should fall behind with the reader
// instead: it returns when its line has been written. video_access_unit and
// audio_frame go this way, so their workers' bounded queues fill up and drop
// to the next key frame (video) or the oldest frames (audio).
class LineWriter
{
public:
	enum class Delivery {
		Guaranteed,
		Latest,
		BestEffort,
	};

	explicit LineWriter(DWORD standardHandle)
		: m_state(std::make_shared<State>())
	{
		m_state->handle = GetStdHandle(standardHandle);
		m_thread = std::thread(&LineWriter::run, m_state);
	}

	~LineWriter()
	{
		close(std::chrono::milliseconds(0));
	}

	LineWriter(const LineWriter&) = delete;
	LineWriter& operator=(const LineWriter&) = delete;

	// Never blocks. Returns false if the line was discarded.
	bool write(std::string line, Delivery delivery = Delivery::Guaranteed, int slot = 0)
	{
		State& state = *m_state;
		std::lock_guard<std::mutex> lock(state.mutex);
		if (!state.accepting)
		{
			return false;
		}

		if (delivery == Delivery::BestEffort)
		{
			if (state.bestEffortBytes + line.size() > kMaxQueuedBestEffortBytes)
			{
				state.discardedLines += 1;
				return false;
			}
			state.bestEffortBytes += line.size();
		}
		else if (delivery == Delivery::Latest)
		{
			for (auto entry = state.queue.begin(); entry != state.queue.end(); ++entry)
			{
				if (entry->delivery == Delivery::Latest && entry->slot == slot)
				{
					state.queue.erase(entry);
					break;
				}
			}
		}

		state.queue.push_back(Entry{std::move(line), delivery, slot, 0});
		state.queued.notify_one();
		return true;
	}

	// Returns true once the line has been written, false if it will not be.
	bool writeAndWait(std::string line)
	{
		State& state = *m_state;
		std::unique_lock<std::mutex> lock(state.mutex);
		if (!state.accepting)
		{
			return false;
		}

		const unsigned long long ticket = ++state.lastTicket;
		state.queue.push_back(Entry{std::move(line), Delivery::Guaranteed, 0, ticket});
		state.queued.notify_one();
		state.progressed.wait(lock, [&state, ticket]() {
			return state.writtenTicket >= ticket || !state.accepting;
		});
		return state.writtenTicket >= ticket;
	}

	unsigned long long discardedLines() const
	{
		std::lock_guard<std::mutex> lock(m_state->mutex);
		return m_state->discardedLines;
	}

	// Accepts no more lines, gives the queued ones the given time to reach the
	// reader and stops. A write that is still blocked after that belongs to a
	// reader that no longer reads: its thread is left behind for the end of
	// the process, with the state it shares kept alive.
	void close(std::chrono::milliseconds flushTimeout)
	{
		if (!m_thread.joinable())
		{
			return;
		}

		State& state = *m_state;
		std::unique_lock<std::mutex> lock(state.mutex);
		state.accepting = false;
		state.closing = true;
		state.queued.notify_one();
		state.progressed.notify_all();
		const bool exited = state.progressed.wait_for(lock, flushTimeout, [&state]() {
			return state.exited;
		});
		if (!exited)
		{
			state.abandoned = true;
			state.queue.clear();
		}
		lock.unlock();

		if (exited)
		{
			m_thread.join();
		}
		else
		{
			m_thread.detach();
		}
	}

private:
	struct Entry {
		std::string line;
		Delivery delivery;
		int slot;
		// Not 0 while a writeAndWait() call waits for this line.
		unsigned long long ticket;
	};

	struct State {
		HANDLE handle = nullptr;
		std::mutex mutex;
		// Wakes the writer thread: a line was queued, or the writer closes.
		std::condition_variable queued;
		// Wakes writeAndWait() and close(): a line they wait for was written,
		// the writer stopped accepting lines, or its thread ended.
		std::condition_variable progressed;
		std::deque<Entry> queue;
		size_t bestEffortBytes = 0;
		unsigned long long discardedLines = 0;
		unsigned long long lastTicket = 0;
		unsigned long long writtenTicket = 0;
		// Cleared when the writer closes or its handle fails.
		bool accepting = true;
		bool closing = false;
		bool abandoned = false;
		bool exited = false;
	};

	static bool writeAll(HANDLE handle, const std::string& line)
	{
		if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
		{
			return false;
		}

		size_t offset = 0;
		while (offset < line.size())
		{
			DWORD written = 0;
			if (!WriteFile(handle, line.data() + offset, static_cast<DWORD>(line.size() - offset), &written, nullptr)
				|| written == 0)
			{
				return false;
			}
			offset += written;
		}
		return true;
	}

	static void run(std::shared_ptr<State> state)
	{
		std::unique_lock<std::mutex> lock(state->mutex);
		while (!state->abandoned)
		{
			state->queued.wait(lock, [&state]() {
				return state->closing || !state->queue.empty();
			});
			if (state->queue.empty())
			{
				break;
			}

			Entry entry = std::move(state->queue.front());
			state->queue.pop_front();
			if (entry.delivery == Delivery::BestEffort)
			{
				state->bestEffortBytes -= entry.line.size();
			}

			lock.unlock();
			entry.line += "\r\n";
			const bool written = writeAll(state->handle, entry.line);
			lock.lock();

			if (!written)
			{
				// The reader is gone, so nothing that is queued can arrive.
				state->accepting = false;
				state->queue.clear();
				state->bestEffortBytes = 0;
				state->progressed.notify_all();
			}
			else if (entry.ticket != 0)
			{
				state->writtenTicket = entry.ticket;
				state->progressed.notify_all();
			}
		}

		state->exited = true;
		state->progressed.notify_all();
	}

	std::shared_ptr<State> m_state;
	std::thread m_thread;
};

// Reads the command lines from the standard input handle. It calls ReadFile
// itself so that the console control handler can interrupt a read.
class CommandReader
{
public:
	enum class Result {
		Line,
		Oversized,
		End,
	};

	CommandReader()
		: m_handle(GetStdHandle(STD_INPUT_HANDLE))
		, m_scanned(0)
		, m_oversized(false)
		, m_ended(false)
	{
	}

	Result next(std::string& line)
	{
		for (;;)
		{
			const size_t newline = m_buffer.find('\n', m_scanned);
			const bool lastLine = newline == std::string::npos && m_ended && (m_oversized || !m_buffer.empty());
			if (newline != std::string::npos || lastLine)
			{
				const size_t length = lastLine ? m_buffer.size() : newline;
				const bool oversized = m_oversized || length > kMaxCommandLineBytes;
				line.assign(m_buffer, 0, oversized ? 0 : length);
				m_buffer.erase(0, lastLine ? length : length + 1);
				m_scanned = 0;
				m_oversized = false;
				return oversized ? Result::Oversized : Result::Line;
			}
			if (m_ended)
			{
				return Result::End;
			}

			m_scanned = m_buffer.size();
			if (m_buffer.size() > kMaxCommandLineBytes)
			{
				// The rest of this line is only read to find its end.
				m_buffer.clear();
				m_scanned = 0;
				m_oversized = true;
			}

			char chunk[4096];
			DWORD received = 0;
			if (!ReadFile(m_handle, chunk, sizeof(chunk), &received, nullptr) || received == 0)
			{
				m_ended = true;
				continue;
			}
			m_buffer.append(chunk, received);
		}
	}

private:
	HANDLE m_handle;
	std::string m_buffer;
	size_t m_scanned;
	bool m_oversized;
	bool m_ended;
};

std::atomic<bool> g_stopRequested{false};
HANDLE g_adapterFinished = nullptr;

// Ctrl+C, Ctrl+Break and the console closing end the adapter the way the
// shutdown command does.
BOOL WINAPI handleConsoleControl(DWORD)
{
	g_stopRequested.store(true);
	// The command loop can be anywhere between testing the flag and blocking in
	// ReadFile, so its read is cancelled until main() reports that the receiver
	// is stopped. Returning earlier would let the system end the process in the
	// middle of that.
	const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	while (WaitForSingleObject(g_adapterFinished, 20) == WAIT_TIMEOUT)
	{
		CancelIoEx(input, nullptr);
	}
	return TRUE;
}

class MirrorSimCallback : public IAirServerCallback
{
public:
	MirrorSimCallback(LineWriter& events, LineWriter& diagnostics)
		: m_events(events)
		, m_diagnostics(diagnostics)
		, m_lastSourceWidth(0)
		, m_lastSourceHeight(0)
		, m_lastOutputWidth(0)
		, m_lastOutputHeight(0)
		, m_pendingApproval(nullptr)
		, m_receiverStopping(false)
		, m_pairingStage(PairingStage::Idle)
		, m_pairingAnnounced(false)
		, m_pairingGeneration(0)
		, m_videoQueueBytes(0)
		, m_videoWorkerStopping(false)
		, m_videoDropUntilKeyframe(false)
		, m_sampleIndex(0)
		, m_lastPts(0)
		, m_lastDuration(kDefaultFrameDurationUs)
		, m_hasLastPts(false)
		, m_audioWorkerStopping(false)
		, m_statsWorkerStopping(false)
		, m_nativeLogEvents(kNativeLogEventBurst, kNativeLogEventIntervalMs)
	{
		m_videoWorker = std::thread(&MirrorSimCallback::runVideoWorker, this);
		m_audioWorker = std::thread(&MirrorSimCallback::runAudioWorker, this);
		m_statsWorker = std::thread(&MirrorSimCallback::runStatsWorker, this);
	}

	~MirrorSimCallback()
	{
		m_statsWorkerStopping.store(true);
		{
			std::lock_guard<std::mutex> lock(m_videoQueueMutex);
			m_videoWorkerStopping = true;
			m_videoQueue.clear();
			m_videoQueueBytes = 0;
		}
		m_videoQueueCv.notify_all();
		{
			std::lock_guard<std::mutex> lock(m_audioQueueMutex);
			m_audioWorkerStopping = true;
			m_audioQueue.clear();
		}
		m_audioQueueCv.notify_all();
		if (m_audioWorker.joinable())
		{
			m_audioWorker.join();
		}
		if (m_videoWorker.joinable())
		{
			m_videoWorker.join();
		}
		if (m_statsWorker.joinable())
		{
			m_statsWorker.join();
		}
	}

	// The receiver is not running when a session is set up or cleared, so no
	// callback runs at the same time.
	void setPendingSession(const std::string& sessionId, const std::string& streamId)
	{
		m_sessionActive.store(false);
		resetPipelineStats();
		resetVideoPipeline();
		clearQueuedAudio();
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			m_sessionId = sessionId;
			m_streamId = streamId;
			resetGeometryLocked();
		}
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		resetPairingLocked();
		m_receiverStopping = false;
	}

	void clearSession()
	{
		m_sessionActive.store(false);
		resetVideoPipeline();
		clearQueuedAudio();
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			m_sessionId.clear();
			m_streamId.clear();
			clearSenderLocked();
		}
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		resetPairingLocked();
	}

	void clearSender()
	{
		m_sessionActive.store(false);
		resetVideoPipeline();
		clearQueuedAudio();
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		if (m_pendingApproval != nullptr)
		{
			rejectPendingApprovalLocked("The iPhone disconnected before pairing completed.");
		}
		std::lock_guard<std::mutex> stateLock(m_stateMutex);
		if (m_pairingStage == PairingStage::Approved)
		{
			// The sender came back on a new connection and was allowed while
			// this session still ran. The library ends the old session before
			// it starts the new one, which that request and the identity it
			// brought belong to.
			resetGeometryLocked();
		}
		else
		{
			resetPairingLocked();
			clearSenderLocked();
		}
	}

	void updateTrustPolicy(
		std::vector<std::string> trustedDeviceIds,
		std::vector<std::string> blockedDeviceIds)
	{
		// A sender whose identity is not verified has an empty fingerprint. No
		// entry of either list may ever stand for that.
		trustedDeviceIds.erase(
			std::remove(trustedDeviceIds.begin(), trustedDeviceIds.end(), std::string()),
			trustedDeviceIds.end());
		blockedDeviceIds.erase(
			std::remove(blockedDeviceIds.begin(), blockedDeviceIds.end(), std::string()),
			blockedDeviceIds.end());

		std::lock_guard<std::mutex> lock(m_pairingMutex);
		m_trustedDeviceIds = std::move(trustedDeviceIds);
		m_blockedDeviceIds = std::move(blockedDeviceIds);
	}

	void emitReceiverReady()
	{
		m_events.write("{\"name\":\"receiver_ready\",\"receiver_id\":\"airplayserver-mirrorsim-adapter\",\"protocol_version\":\"0.8.0\",\"capabilities\":[\"stdio-jsonl\",\"session-control\",\"h264-access-units\",\"pcm-audio\",\"sender-volume\",\"video-geometry\",\"video-sender-state\",\"device-identity\",\"authenticated-device-identity\",\"pairing-status\",\"pairing-trust-control\",\"pairing-challenge\",\"sender-reconnect\",\"external-dnssd\"]}");
	}

	void emitReceiverError(const std::string& code, const std::string& message, bool recoverable,
		LineWriter::Delivery delivery = LineWriter::Delivery::Guaranteed)
	{
		std::ostringstream event;
		event << "{\"name\":\"receiver_error\",\"code\":\"" << jsonEscape(code)
			  << "\",\"message\":\"" << jsonEscape(message)
			  << "\",\"recoverable\":" << (recoverable ? "true" : "false") << "}";
		m_events.write(event.str(), delivery);
	}

	// startError is one of FG_SERVER_*.
	void emitStartFailed(int startError)
	{
		std::string cause = "other";
		std::string message = "The AirPlay receiver could not start.";
		switch (startError)
		{
		case FG_SERVER_ERROR_BONJOUR:
			cause = "bonjour";
			message = "The AirPlay receiver could not start because the Bonjour service is not available.";
			break;
		case FG_SERVER_ERROR_PORT_IN_USE:
			cause = "port_in_use";
			message = "The AirPlay receiver could not start because TCP port " + std::to_string(kRaopPort)
				+ " or " + std::to_string(kAirPlayPort) + " is already in use.";
			break;
		case FG_SERVER_ERROR_INVALID_NAME:
			cause = "invalid_name";
			message = "The AirPlay receiver could not start because its name is not valid.";
			break;
		default:
			break;
		}

		std::ostringstream event;
		event << "{\"name\":\"receiver_error\",\"code\":\"start_failed\",\"message\":\"" << jsonEscape(message)
			  << "\",\"recoverable\":false,\"cause\":\"" << jsonEscape(cause) << "\"}";
		m_events.write(event.str());
	}

	void emitDiscontinuity(const std::string& reason, bool requiresRefresh)
	{
		std::string streamId;
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			streamId = m_streamId.empty() ? "unknown-stream" : m_streamId;
		}

		std::ostringstream event;
		event << "{\"name\":\"stream_discontinuity\",\"stream_id\":\"" << jsonEscape(streamId)
			  << "\",\"reason\":\"" << jsonEscape(reason)
			  << "\",\"requires_init_segment_refresh\":" << (requiresRefresh ? "true" : "false") << "}";
		m_events.write(event.str());
	}

	virtual bool requestPinApproval(const char* remoteAddress, const char* pin) override
	{
		// Headless sessions use pairing approval, not an on-screen PIN.
		(void)remoteAddress;
		(void)pin;
		return false;
	}

	virtual bool approvePairingRequest(
		const char* remoteName,
		const char* remoteDeviceId,
		const char* remoteModel,
		const char* remoteOsName,
		const char* remoteOsVersion,
		const char* remoteOsBuildVersion,
		const char* remoteSourceVersion,
		const char* pairingFingerprint) override
	{
		(void)remoteDeviceId;
		const std::string deviceName = senderNameOrDefault(remoteName);
		// The library passes a fingerprint only for an identity that pair-verify
		// has proven. A sender without one is nobody in particular: it matches
		// neither list below, and the user is asked.
		const std::string deviceId = pairingFingerprint ? pairingFingerprint : "";
		const std::string deviceModel = remoteModel ? remoteModel : "";
		const std::string deviceOsName = remoteOsName ? remoteOsName : "";
		const std::string deviceOsVersion = remoteOsVersion ? remoteOsVersion : "";
		const std::string deviceOsBuildVersion = remoteOsBuildVersion ? remoteOsBuildVersion : "";
		const std::string deviceSourceVersion = remoteSourceVersion ? remoteSourceVersion : "";
		const std::string sessionId = pendingSessionId();

		PendingApproval approval;
		std::unique_lock<std::mutex> lock(m_pairingMutex);
		if (m_receiverStopping)
		{
			return false;
		}
		if (m_pendingApproval != nullptr)
		{
			emitReceiverError("pairing_busy", "Another iPhone pairing request is already awaiting approval.", true,
				LineWriter::Delivery::BestEffort);
			return false;
		}

		{
			std::lock_guard<std::mutex> stateLock(m_stateMutex);
			m_deviceName = deviceName;
			m_deviceId = deviceId;
			m_deviceModel = deviceModel;
			m_deviceOsName = deviceOsName;
			m_deviceOsVersion = deviceOsVersion;
			m_deviceOsBuildVersion = deviceOsBuildVersion;
			m_deviceSourceVersion = deviceSourceVersion;
		}
		if (m_pairingStage != PairingStage::Handshake)
		{
			beginPairingLocked(sessionId);
		}
		approval.correlation = m_pairing;

		if (!deviceId.empty()
			&& std::find(m_blockedDeviceIds.begin(), m_blockedDeviceIds.end(), deviceId) != m_blockedDeviceIds.end())
		{
			const LineWriter::Delivery delivery = pairingEndDeliveryLocked();
			emitPairingStateLocked(approval.correlation, "failed", "confirm-only", std::string(), "This iPhone is blocked on this PC.", false, delivery);
			finishPairingLocked();
			emitReceiverError("pairing_blocked", "This iPhone is blocked on this PC.", true, delivery);
			return false;
		}

		if (!deviceId.empty()
			&& std::find(m_trustedDeviceIds.begin(), m_trustedDeviceIds.end(), deviceId) != m_trustedDeviceIds.end())
		{
			m_pairingStage = PairingStage::Approved;
			m_pairingAnnounced = true;
			emitPairingStateLocked(approval.correlation, "verifying", "confirm-only", "Trusted device recognized on this PC.", std::string(), false);
			return true;
		}

		m_pendingApproval = &approval;
		m_pairingStage = PairingStage::AwaitingTrust;
		m_pairingAnnounced = true;
		emitPairingStateLocked(
			approval.correlation,
			"awaiting-trust",
			"confirm-only",
			"Approve this iPhone before MirrorSim starts streaming.",
			std::string(),
			true);

		const bool answered = m_pairingCv.wait_for(lock, std::chrono::seconds(90), [&approval]() {
			return approval.decision != ApprovalDecision::Waiting;
		});
		if (!answered)
		{
			// Nobody took the request, so it is still the pending one.
			rejectPendingApprovalLocked("Pairing approval timed out.");
		}
		return approval.decision == ApprovalDecision::Approved;
	}

	bool confirmPendingTrust(const std::string& sessionId, const std::string& challengeId)
	{
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		if (!isPendingApprovalLocked(sessionId, challengeId))
		{
			return false;
		}

		const PendingApproval* approval = answerPendingApprovalLocked(ApprovalDecision::Approved);
		emitPairingStateLocked(approval->correlation, "verifying", "confirm-only", "MirrorSim approved this iPhone. Finishing the AirPlay handshake.", std::string(), false);
		return true;
	}

	bool cancelPendingTrust(const std::string& sessionId, const std::string& challengeId)
	{
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		if (!isPendingApprovalLocked(sessionId, challengeId))
		{
			return false;
		}

		const PendingApproval* approval = answerPendingApprovalLocked(ApprovalDecision::Rejected);
		emitPairingStateLocked(approval->correlation, "idle", "none", std::string(), std::string(), false);
		return true;
	}

	// Called before the receiver stops. fgServerStop() joins the thread that
	// waits in approvePairingRequest(), so from here on no approval may be
	// pending or begin.
	void closeApprovals(const std::string& reason)
	{
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		m_receiverStopping = true;
		if (m_pendingApproval != nullptr)
		{
			rejectPendingApprovalLocked(reason);
		}
	}

	virtual void connected(const char* remoteName, const char* remoteDeviceId) override
	{
		m_senderPaused.store(false);
		m_mirrorTransportInterrupted.store(false);
		m_sessionActive.store(true);
		std::string sessionId;
		std::string streamId;
		std::string deviceName = senderNameOrDefault(remoteName);
		std::string deviceId;
		std::string deviceModel;
		std::string deviceOsName;
		std::string deviceOsVersion;
		std::string deviceOsBuildVersion;
		std::string deviceSourceVersion;
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			sessionId = m_sessionId.empty() ? "session-unknown" : m_sessionId;
			streamId = m_streamId.empty() ? "stream-unknown" : m_streamId;
			m_deviceName = deviceName;
			deviceId = m_deviceId;
			deviceModel = m_deviceModel;
			deviceOsName = m_deviceOsName;
			deviceOsVersion = m_deviceOsVersion;
			deviceOsBuildVersion = m_deviceOsBuildVersion;
			deviceSourceVersion = m_deviceSourceVersion;
		}

		std::ostringstream event;
		event << "{\"name\":\"session_started\",\"session_id\":\"" << jsonEscape(sessionId)
			  << "\",\"stream_id\":\"" << jsonEscape(streamId)
			  << "\",\"device_name\":\"" << jsonEscape(deviceName) << "\"";

		if (!deviceId.empty())
		{
			event << ",\"device_id\":\"" << jsonEscape(deviceId) << "\"";
		}

		if (!deviceModel.empty())
		{
			event << ",\"device_model\":\"" << jsonEscape(deviceModel) << "\"";
		}

		if (!deviceOsName.empty())
		{
			event << ",\"device_os_name\":\"" << jsonEscape(deviceOsName) << "\"";
		}

		if (!deviceOsVersion.empty())
		{
			event << ",\"device_os_version\":\"" << jsonEscape(deviceOsVersion) << "\"";
		}

		if (!deviceOsBuildVersion.empty())
		{
			event << ",\"device_os_build_version\":\"" << jsonEscape(deviceOsBuildVersion) << "\"";
		}

		if (!deviceSourceVersion.empty())
		{
			event << ",\"device_source_version\":\"" << jsonEscape(deviceSourceVersion) << "\"";
		}

		event << "}";
		m_events.write(event.str());

		std::lock_guard<std::mutex> lock(m_pairingMutex);
		PairingCorrelation correlation;
		if (m_pairingStage == PairingStage::Handshake || m_pairingStage == PairingStage::Approved)
		{
			correlation = m_pairing;
			finishPairingLocked();
		}
		else
		{
			// Nothing led up to this session, or another request still waits
			// for its answer and keeps its own correlation.
			correlation = nextPairingCorrelationLocked(sessionId);
		}
		emitPairingStateLocked(correlation, "paired", "none", std::string(), std::string(), false);
	}

	virtual void disconnected(const char* remoteName, const char* remoteDeviceId) override
	{
		(void)remoteName;
		(void)remoteDeviceId;
		emitDiscontinuity("sender_disconnected", true);
		clearSender();
	}

	virtual void outputAudio(SFgAudioFrame* data, const char* remoteName, const char* remoteDeviceId) override
	{
		(void)remoteName;
		(void)remoteDeviceId;
		if (!data || !data->data || data->dataLen == 0 || data->dataLen > kMaxAudioFrameBytes
			|| data->sampleRate < 8000 || data->sampleRate > 192000
			|| data->channels == 0 || data->channels > 2 || data->bitsPerSample != 16
			|| data->dataLen % (data->channels * 2) != 0)
		{
			m_audioDropped.fetch_add(1);
			emitInvalidAudioDiagnostic("The receiver dropped invalid PCM audio.");
			return;
		}
		m_audioReceived.fetch_add(1);
		m_lastAudioInputTick.store(GetTickCount64());

		PendingAudioFrame frame;
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			frame.streamId = m_streamId.empty() ? "stream-unknown" : m_streamId;
		}
		frame.pts = data->pts;
		frame.sampleRate = data->sampleRate;
		frame.channels = data->channels;
		frame.bitsPerSample = data->bitsPerSample;
		frame.payload.assign(data->data, data->data + data->dataLen);

		{
			std::lock_guard<std::mutex> lock(m_audioQueueMutex);
			while (m_audioQueue.size() >= kMaxQueuedAudioFrames)
			{
				m_audioQueue.pop_front();
				m_audioDropped.fetch_add(1);
			}
			m_audioQueue.push_back(std::move(frame));
		}
		m_audioQueueCv.notify_one();
	}

	virtual void outputH264AccessUnit(SFgH264AccessUnit* data, const char* remoteName, const char* remoteDeviceId) override
	{
		(void)remoteName;
		(void)remoteDeviceId;
		if (!data || !data->data || data->dataLen == 0 || data->dataLen > kMaxAccessUnitBytes)
		{
			m_videoDropped.fetch_add(1);
			emitReceiverError("invalid_video_access_unit", "The receiver dropped an invalid or oversized H.264 access unit.", true,
				LineWriter::Delivery::BestEffort);
			return;
		}
		m_mirrorTransportInterrupted.store(false);
		m_videoReceived.fetch_add(1);
		PendingVideoAccessUnit frame;
		unsigned int duration = data->duration;
		const AnnexBNalSummary nalSummary = inspectAnnexBNals(data->data, data->dataLen);
		if (nalSummary.containsVcl)
		{
			m_videoFramesReceived.fetch_add(1);
			m_lastVideoInputTick.store(GetTickCount64());
			if (m_senderPaused.load())
			{
				// Video that arrives after a pause is the resume, whether or
				// not it was announced.
				reportSenderPaused(false);
			}
		}
		const bool callbackHeaderKey = data->isKey != 0;
		if (callbackHeaderKey)
		{
			m_videoHeaderKeyFlags.fetch_add(1);
		}
		if (nalSummary.containsIdr)
		{
			m_videoIdrAccessUnits.fetch_add(1);
		}
		frame.codecConfig = !nalSummary.containsVcl && (nalSummary.containsSps || nalSummary.containsPps);
		if (frame.codecConfig)
		{
			m_videoCodecOnlyCallbacks.fetch_add(1);
		}
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			frame.streamId = m_streamId.empty() ? "stream-unknown" : m_streamId;
		}
		frame.keyframe = nalSummary.containsIdr;
		frame.pts = data->pts;
		frame.dts = data->dts;
		frame.payload.assign(data->data, data->data + data->dataLen);

		{
			std::lock_guard<std::mutex> lock(m_videoQueueMutex);
			// m_codecConfig is the configuration the consumer has or is going
			// to get: one that was queued leaves the queue only by being
			// emitted, or in resetVideoPipeline(), which forgets it here too.
			if (frame.codecConfig && frame.payload == m_codecConfig)
			{
				m_videoDuplicateCodecCallbacks.fetch_add(1);
				return;
			}
			if (callbackHeaderKey && !nalSummary.containsIdr)
			{
				m_videoHeaderKeyWithoutIdr.fetch_add(1);
			}
			if (!callbackHeaderKey && nalSummary.containsIdr)
			{
				m_videoIdrWithoutHeaderKey.fetch_add(1);
			}
			frame.sampleIndex = m_sampleIndex++;

			if (m_hasLastPts && data->pts > m_lastPts)
			{
				const unsigned long long delta = data->pts - m_lastPts;
				if (delta <= (std::numeric_limits<unsigned int>::max)())
				{
					const unsigned int observedDuration = static_cast<unsigned int>(delta);
					if (observedDuration >= kMinFrameDurationUs && observedDuration <= kMaxFrameDurationUs)
					{
						m_lastDuration = observedDuration;
					}
					if (duration == 0)
					{
						duration = observedDuration;
					}
				}
			}

			if (duration == 0)
			{
				duration = m_lastDuration;
			}

			if (data->pts > 0)
			{
				m_lastPts = data->pts;
				m_hasLastPts = true;
			}
			frame.duration = duration;

			if (m_videoQueue.size() >= kMaxQueuedVideoFrames
				|| m_videoQueueBytes + frame.payload.size() > kMaxQueuedVideoBytes)
			{
				dropQueuedVideoLocked();
			}

			if (m_videoDropUntilKeyframe && !nalSummary.containsIdr && !frame.codecConfig)
			{
				m_videoDropped.fetch_add(1);
				return;
			}

			if (nalSummary.containsIdr)
			{
				m_videoDropUntilKeyframe = false;
			}
			if (frame.codecConfig)
			{
				m_codecConfig = frame.payload;
			}
			m_videoQueueBytes += frame.payload.size();
			m_videoQueue.push_back(std::move(frame));
		}
		m_videoQueueCv.notify_one();
	}

	virtual void outputVideo(SFgVideoFrame* data, const char* remoteName, const char* remoteDeviceId) override
	{
		(void)data;
		(void)remoteName;
		(void)remoteDeviceId;
	}

	virtual void videoGeometryChanged(float sourceWidth, float sourceHeight,
		float outputWidth, float outputHeight,
		const char* remoteName, const char* remoteDeviceId) override
	{
		(void)remoteName;
		(void)remoteDeviceId;
		if (!m_sessionActive.load() || !isPlausibleVideoDimension(sourceWidth) || !isPlausibleVideoDimension(sourceHeight)
			|| !isPlausibleVideoDimension(outputWidth) || !isPlausibleVideoDimension(outputHeight))
		{
			return;
		}

		const unsigned int sourceWidthPixels = static_cast<unsigned int>(std::lround(sourceWidth));
		const unsigned int sourceHeightPixels = static_cast<unsigned int>(std::lround(sourceHeight));
		const unsigned int outputWidthPixels = static_cast<unsigned int>(std::lround(outputWidth));
		const unsigned int outputHeightPixels = static_cast<unsigned int>(std::lround(outputHeight));
		std::string streamId;
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			if (m_lastSourceWidth == sourceWidthPixels && m_lastSourceHeight == sourceHeightPixels
				&& m_lastOutputWidth == outputWidthPixels && m_lastOutputHeight == outputHeightPixels)
			{
				return;
			}
			m_lastSourceWidth = sourceWidthPixels;
			m_lastSourceHeight = sourceHeightPixels;
			m_lastOutputWidth = outputWidthPixels;
			m_lastOutputHeight = outputHeightPixels;
			streamId = m_streamId.empty() ? "stream-unknown" : m_streamId;
		}

		std::ostringstream event;
		event << "{\"name\":\"video_geometry_changed\",\"stream_id\":\"" << jsonEscape(streamId)
			  << "\",\"source_width\":" << sourceWidthPixels
			  << ",\"source_height\":" << sourceHeightPixels
			  << ",\"output_width\":" << outputWidthPixels
			  << ",\"output_height\":" << outputHeightPixels << "}";
		m_events.write(event.str(), LineWriter::Delivery::Latest, kVideoGeometrySlot);
	}

	virtual void videoSenderPausedChanged(bool paused,
		const char* remoteName, const char* remoteDeviceId) override
	{
		(void)remoteName;
		(void)remoteDeviceId;
		reportSenderPaused(paused);
	}

	virtual void setVolume(float volume, const char* remoteName, const char* remoteDeviceId) override
	{
		(void)remoteName;
		(void)remoteDeviceId;
		if (!m_sessionActive.load() || !std::isfinite(volume))
		{
			return;
		}

		std::string streamId;
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			streamId = m_streamId;
		}
		if (streamId.empty())
		{
			return;
		}

		std::ostringstream event;
		event.precision(std::numeric_limits<float>::max_digits10);
		event << "{\"name\":\"audio_volume_changed\",\"stream_id\":\"" << jsonEscape(streamId)
			  << "\",\"volume_db\":" << volume << "}";
		m_events.write(event.str(), LineWriter::Delivery::Latest, kVolumeSlot);
	}

	virtual void receiverEvent(int event) override
	{
		switch (event)
		{
		case FG_EVENT_PAIRING_STARTED:
			reportPairingStarted();
			break;
		case FG_EVENT_PAIRING_FAILED:
			reportPairingFailed();
			break;
		case FG_EVENT_AUDIO_DECODE_ERROR:
			m_audioDropped.fetch_add(1);
			emitInvalidAudioDiagnostic("The receiver could not decode an audio packet.");
			break;
		case FG_EVENT_MIRROR_TRANSPORT_LOST:
			// A pause control packet by itself is harmless. Once the data socket is
			// gone, always surface bounded reconnect handling; otherwise a pause
			// immediately followed by FIN can leave the desktop falsely live forever.
			if (m_sessionActive.load() && !m_mirrorTransportInterrupted.exchange(true))
			{
				emitDiscontinuity("mirror_transport_interrupted", false);
			}
			break;
		default:
			break;
		}
	}

	// The library calls this with its logger locked, from every thread it has.
	virtual void log(int level, const char* msg) override
	{
		const std::string message = msg ? msg : "native receiver error";
		// A sender can provoke error lines as fast as it can send packets, so
		// only some of them are reported; the rest are counted.
		bool reportError = false;
		if (level <= 3)
		{
			reportError = m_nativeLogEvents.tryAcquire();
			if (!reportError)
			{
				m_nativeLogErrorsSuppressed.fetch_add(1);
			}
		}

		const char* category = diagnosticCategory(message);
		if (category == nullptr && reportError)
		{
			category = "[native-error]";
		}
		if (category != nullptr)
		{
			writeDiagnostic(std::string(category) + " level=" + std::to_string(level) + " " + message);
		}
		if (reportError)
		{
			emitReceiverError("native_receiver_log", message, true, LineWriter::Delivery::BestEffort);
		}
	}

private:
	void resetPipelineStats()
	{
		m_videoReceived.store(0);
		m_videoFramesReceived.store(0);
		m_videoEmitted.store(0);
		m_videoDropped.store(0);
		m_videoHeaderKeyFlags.store(0);
		m_videoIdrAccessUnits.store(0);
		m_videoCodecOnlyCallbacks.store(0);
		m_videoDuplicateCodecCallbacks.store(0);
		m_videoHeaderKeyWithoutIdr.store(0);
		m_videoIdrWithoutHeaderKey.store(0);
		m_mirrorPauseEvents.store(0);
		m_mirrorResumeEvents.store(0);
		m_audioReceived.store(0);
		m_audioEmitted.store(0);
		m_audioDropped.store(0);
		m_lastVideoInputTick.store(0);
		m_lastAudioInputTick.store(0);
		m_lastInvalidAudioDiagnosticTick.store(0);
		m_lastMirrorStateDiagnosticTick.store(0);
		m_mirrorTransportInterrupted.store(false);
	}

	bool claimMirrorStateDiagnosticWindow()
	{
		const unsigned long long now = GetTickCount64();
		unsigned long long previous = m_lastMirrorStateDiagnosticTick.load();
		while (previous == 0 || now - previous >= kMirrorStateDiagnosticIntervalMs)
		{
			if (m_lastMirrorStateDiagnosticTick.compare_exchange_weak(previous, now))
			{
				return true;
			}
		}
		return false;
	}

	bool claimInvalidAudioDiagnosticWindow()
	{
		const unsigned long long now = GetTickCount64();
		unsigned long long previous = m_lastInvalidAudioDiagnosticTick.load();
		while (previous == 0 || now - previous >= kInvalidAudioDiagnosticIntervalMs)
		{
			if (m_lastInvalidAudioDiagnosticTick.compare_exchange_weak(previous, now))
			{
				return true;
			}
		}
		return false;
	}

	void writeDiagnostic(std::string line)
	{
		// One message is one line, whatever a sender put into a name or a URL.
		for (char& ch : line)
		{
			const unsigned char value = static_cast<unsigned char>(ch);
			if (value < 0x20 || value == 0x7F)
			{
				ch = ' ';
			}
		}
		m_diagnostics.write(std::move(line), LineWriter::Delivery::BestEffort);
	}

	void emitInvalidAudioDiagnostic(const std::string& message)
	{
		if (m_sessionActive.load() && claimInvalidAudioDiagnosticWindow())
		{
			writeDiagnostic("[native-audio] " + message
				+ " Additional audio decode errors are suppressed for five seconds.");
		}
	}

	void reportSenderPaused(bool paused)
	{
		if (!m_sessionActive.load() || m_senderPaused.exchange(paused) == paused)
		{
			return;
		}

		if (paused)
		{
			m_mirrorPauseEvents.fetch_add(1);
		}
		else
		{
			m_mirrorResumeEvents.fetch_add(1);
		}
		if (claimMirrorStateDiagnosticWindow())
		{
			writeDiagnostic(paused
				? "[native-transport] level=6 Mirror video stream paused by sender"
				: "[native-transport] level=6 Mirror video stream resumed by sender");
		}

		std::string streamId;
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			streamId = m_streamId;
		}
		if (streamId.empty())
		{
			return;
		}

		std::ostringstream event;
		event << "{\"name\":\"video_sender_state_changed\",\"stream_id\":\"" << jsonEscape(streamId)
			  << "\",\"paused\":" << (paused ? "true" : "false") << "}";
		m_events.write(event.str(), LineWriter::Delivery::Latest, kSenderStateSlot);
	}

	std::string pendingSessionId()
	{
		std::lock_guard<std::mutex> lock(m_stateMutex);
		return m_sessionId;
	}

	// The functions below that end in Locked are called with m_pairingMutex
	// held. Pairing events are queued under that lock too, so they leave in the
	// order in which the pairing changed, whichever thread changed it.

	PairingCorrelation nextPairingCorrelationLocked(const std::string& requestedSessionId)
	{
		const std::string sessionId = requestedSessionId.empty() ? "session-unknown" : requestedSessionId;
		return {sessionId, sessionId + "-" + std::to_string(++m_pairingGeneration)};
	}

	void beginPairingLocked(const std::string& sessionId)
	{
		m_pairing = nextPairingCorrelationLocked(sessionId);
		m_pairingStage = PairingStage::Handshake;
		m_pairingAnnounced = false;
	}

	// For the correlation that just got its final event: "paired", "failed" or
	// "idle". Whatever pairs next starts a new one.
	void finishPairingLocked()
	{
		m_pairingStage = PairingStage::Idle;
		m_pairingAnnounced = false;
	}

	void resetPairingLocked()
	{
		m_pairing = PairingCorrelation();
		finishPairingLocked();
	}

	// The end of a pairing that the consumer was told about has to reach it.
	// One it never heard of is only reported while there is room.
	LineWriter::Delivery pairingEndDeliveryLocked() const
	{
		return m_pairingAnnounced ? LineWriter::Delivery::Guaranteed : LineWriter::Delivery::BestEffort;
	}

	bool isPendingApprovalLocked(const std::string& sessionId, const std::string& challengeId) const
	{
		return m_pendingApproval != nullptr
			&& !sessionId.empty()
			&& !challengeId.empty()
			&& sessionId == m_pendingApproval->correlation.sessionId
			&& challengeId == m_pendingApproval->correlation.challengeId;
	}

	// Takes the pending request from the thread that waits for it. The caller
	// emits the event that goes with the answer before it releases the lock,
	// so every request ends with exactly one. The request holds the current
	// correlation for as long as it is pending.
	PendingApproval* answerPendingApprovalLocked(ApprovalDecision decision)
	{
		PendingApproval* approval = m_pendingApproval;
		m_pendingApproval = nullptr;
		approval->decision = decision;
		if (decision == ApprovalDecision::Approved)
		{
			m_pairingStage = PairingStage::Approved;
		}
		else
		{
			finishPairingLocked();
		}
		m_pairingCv.notify_all();
		return approval;
	}

	void rejectPendingApprovalLocked(const std::string& reason)
	{
		const PendingApproval* approval = answerPendingApprovalLocked(ApprovalDecision::Rejected);
		emitPairingStateLocked(approval->correlation, "failed", "confirm-only", std::string(), reason, false);
		emitReceiverError("pairing_rejected", reason, true);
	}

	// FG_EVENT_PAIRING_* name no connection, and any host on the network can
	// cause them. They only ever move a pairing that nobody was asked about
	// yet (a request that reached the user has its handshake behind it), and
	// their events name no sender: the one this adapter knows may be another.
	void reportPairingStarted()
	{
		const std::string sessionId = pendingSessionId();
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		if (m_receiverStopping || m_pairingStage == PairingStage::Handshake
			|| m_pairingStage == PairingStage::AwaitingTrust)
		{
			return;
		}

		beginPairingLocked(sessionId);
		m_pairingAnnounced = emitPairingStateLocked(
			m_pairing,
			"verifying",
			"none",
			"MirrorSim is negotiating AirPlay trust with the sender.",
			std::string(),
			false,
			LineWriter::Delivery::BestEffort,
			false);
	}

	void reportPairingFailed()
	{
		const std::string sessionId = pendingSessionId();
		std::lock_guard<std::mutex> lock(m_pairingMutex);
		if (m_receiverStopping || m_pairingStage == PairingStage::AwaitingTrust
			|| m_pairingStage == PairingStage::Approved)
		{
			return;
		}

		if (m_pairingStage == PairingStage::Idle)
		{
			beginPairingLocked(sessionId);
		}
		emitPairingStateLocked(m_pairing, "failed", "none", std::string(), "The AirPlay pairing handshake failed.", false,
			pairingEndDeliveryLocked(), false);
		finishPairingLocked();
	}

	bool emitPairingStateLocked(
		const PairingCorrelation& correlation,
		const std::string& phase,
		const std::string& entryMode,
		const std::string& prompt,
		const std::string& failureMessage,
		bool canTrust,
		LineWriter::Delivery delivery = LineWriter::Delivery::Guaranteed,
		bool namesSender = true)
	{
		std::string deviceName;
		std::string deviceId;
		std::string deviceModel;
		std::string deviceOsName;
		std::string deviceOsVersion;
		std::string deviceOsBuildVersion;
		std::string deviceSourceVersion;
		if (namesSender)
		{
			std::lock_guard<std::mutex> lock(m_stateMutex);
			deviceName = m_deviceName;
			deviceId = m_deviceId;
			deviceModel = m_deviceModel;
			deviceOsName = m_deviceOsName;
			deviceOsVersion = m_deviceOsVersion;
			deviceOsBuildVersion = m_deviceOsBuildVersion;
			deviceSourceVersion = m_deviceSourceVersion;
		}

		std::ostringstream event;
		event << "{\"name\":\"pairing_state_changed\",\"phase\":\"" << jsonEscape(phase) << "\"";

		if (!entryMode.empty())
		{
			event << ",\"entry_mode\":\"" << jsonEscape(entryMode) << "\"";
		}

		if (!deviceName.empty())
		{
			event << ",\"device_name\":\"" << jsonEscape(deviceName) << "\"";
		}

		if (!deviceId.empty())
		{
			event << ",\"device_id\":\"" << jsonEscape(deviceId) << "\"";
		}

		if (!deviceModel.empty())
		{
			event << ",\"device_model\":\"" << jsonEscape(deviceModel) << "\"";
		}

		if (!deviceOsName.empty())
		{
			event << ",\"device_os_name\":\"" << jsonEscape(deviceOsName) << "\"";
		}

		if (!deviceOsVersion.empty())
		{
			event << ",\"device_os_version\":\"" << jsonEscape(deviceOsVersion) << "\"";
		}

		if (!deviceOsBuildVersion.empty())
		{
			event << ",\"device_os_build_version\":\"" << jsonEscape(deviceOsBuildVersion) << "\"";
		}

		if (!deviceSourceVersion.empty())
		{
			event << ",\"device_source_version\":\"" << jsonEscape(deviceSourceVersion) << "\"";
		}

		event << ",\"session_id\":\"" << jsonEscape(correlation.sessionId) << "\"";
		event << ",\"challenge_id\":\"" << jsonEscape(correlation.challengeId) << "\"";

		if (!prompt.empty())
		{
			event << ",\"prompt\":\"" << jsonEscape(prompt) << "\"";
		}

		if (!failureMessage.empty())
		{
			event << ",\"failure_message\":\"" << jsonEscape(failureMessage) << "\"";
		}

		event << ",\"can_trust\":" << (canTrust ? "true" : "false") << "}";
		return m_events.write(event.str(), delivery);
	}

	void runStatsWorker()
	{
		unsigned int ticks = 0;
		unsigned long long reportedOutputLosses = 0;
		while (!m_statsWorkerStopping.load())
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
			if (m_statsWorkerStopping.load() || !m_sessionActive.load() || ++ticks % 4 != 0)
			{
				continue;
			}

			size_t videoDepth = 0;
			size_t videoBytes = 0;
			size_t audioDepth = 0;
			{
				std::lock_guard<std::mutex> lock(m_videoQueueMutex);
				videoDepth = m_videoQueue.size();
				videoBytes = m_videoQueueBytes;
			}
			{
				std::lock_guard<std::mutex> lock(m_audioQueueMutex);
				audioDepth = m_audioQueue.size();
			}

			const unsigned long long now = GetTickCount64();
			const unsigned long long lastVideo = m_lastVideoInputTick.load();
			const unsigned long long lastAudio = m_lastAudioInputTick.load();
			std::ostringstream line;
			line << "[pipeline] video_au_in=" << m_videoReceived.load()
				<< " video_frame_in=" << m_videoFramesReceived.load()
				<< " video_out=" << m_videoEmitted.load()
				<< " video_drop=" << m_videoDropped.load()
				<< " header_key=" << m_videoHeaderKeyFlags.load()
				<< " actual_idr=" << m_videoIdrAccessUnits.load()
				<< " codec_only=" << m_videoCodecOnlyCallbacks.load()
				<< " codec_dupe=" << m_videoDuplicateCodecCallbacks.load()
				<< " header_key_no_idr=" << m_videoHeaderKeyWithoutIdr.load()
				<< " idr_no_header_key=" << m_videoIdrWithoutHeaderKey.load()
				<< " mirror_pause=" << m_mirrorPauseEvents.load()
				<< " mirror_resume=" << m_mirrorResumeEvents.load()
				<< " video_q=" << videoDepth
				<< " video_q_bytes=" << videoBytes
				<< " video_age_ms=" << (lastVideo == 0 ? 0 : now - lastVideo)
				<< " audio_in=" << m_audioReceived.load()
				<< " audio_out=" << m_audioEmitted.load()
				<< " audio_drop=" << m_audioDropped.load()
				<< " audio_q=" << audioDepth
				<< " audio_age_ms=" << (lastAudio == 0 ? 0 : now - lastAudio);
			writeDiagnostic(line.str());

			// What was discarded or held back instead of written, when it changed.
			const unsigned long long eventDrops = m_events.discardedLines();
			const unsigned long long logDrops = m_diagnostics.discardedLines();
			const unsigned long long errorsSuppressed = m_nativeLogErrorsSuppressed.load();
			if (eventDrops + logDrops + errorsSuppressed != reportedOutputLosses)
			{
				reportedOutputLosses = eventDrops + logDrops + errorsSuppressed;
				writeDiagnostic("[output] event_drop=" + std::to_string(eventDrops)
					+ " log_drop=" + std::to_string(logDrops)
					+ " native_error_suppressed=" + std::to_string(errorsSuppressed));
			}
		}
	}

	void resetVideoPipeline()
	{
		std::lock_guard<std::mutex> lock(m_videoQueueMutex);
		m_videoQueue.clear();
		m_videoQueueBytes = 0;
		m_videoDropUntilKeyframe = false;
		m_sampleIndex = 0;
		m_lastPts = 0;
		m_lastDuration = kDefaultFrameDurationUs;
		m_hasLastPts = false;
		m_codecConfig.clear();
	}

	// The consumer is too far behind: what is queued is dropped and video
	// resumes with the next key frame. The newest queued codec configuration
	// stays, because the sender does not repeat it and the key frame cannot be
	// decoded without it. Called with m_videoQueueMutex held.
	void dropQueuedVideoLocked()
	{
		PendingVideoAccessUnit codecConfig;
		bool hasCodecConfig = false;
		for (auto frame = m_videoQueue.rbegin(); frame != m_videoQueue.rend(); ++frame)
		{
			if (frame->codecConfig)
			{
				codecConfig = std::move(*frame);
				hasCodecConfig = true;
				break;
			}
		}

		m_videoDropped.fetch_add(static_cast<unsigned long long>(m_videoQueue.size() - (hasCodecConfig ? 1 : 0)));
		m_videoQueue.clear();
		m_videoQueueBytes = 0;
		if (hasCodecConfig)
		{
			m_videoQueueBytes = codecConfig.payload.size();
			m_videoQueue.push_back(std::move(codecConfig));
		}
		m_videoDropUntilKeyframe = true;
	}

	void runVideoWorker()
	{
		while (true)
		{
			PendingVideoAccessUnit frame;
			{
				std::unique_lock<std::mutex> lock(m_videoQueueMutex);
				m_videoQueueCv.wait(lock, [this]() {
					return m_videoWorkerStopping || !m_videoQueue.empty();
				});
				if (m_videoWorkerStopping)
				{
					return;
				}

				frame = std::move(m_videoQueue.front());
				m_videoQueue.pop_front();
				m_videoQueueBytes -= frame.payload.size();
			}

			const std::string payload = base64Encode(frame.payload.data(), frame.payload.size());
			std::ostringstream event;
			event << "{\"name\":\"video_access_unit\",\"stream_id\":\"" << jsonEscape(frame.streamId)
				  << "\",\"sample_index\":" << frame.sampleIndex
				  << ",\"keyframe\":" << (frame.keyframe ? "true" : "false")
				  << ",\"codec_config\":" << (frame.codecConfig ? "true" : "false")
				  << ",\"pts\":" << frame.pts
				  << ",\"dts\":" << frame.dts
				  << ",\"duration\":" << frame.duration
				  << ",\"payloadBase64\":\"" << payload << "\"}";
			// Waiting here keeps this worker behind the consumer, and its
			// bounded queue then decides which frames are dropped.
			if (m_events.writeAndWait(event.str()))
			{
				m_videoEmitted.fetch_add(1);
			}
		}
	}

	void clearQueuedAudio()
	{
		std::lock_guard<std::mutex> lock(m_audioQueueMutex);
		m_audioQueue.clear();
	}

	void runAudioWorker()
	{
		while (true)
		{
			PendingAudioFrame frame;
			size_t combinedFrames = 1;
			{
				std::unique_lock<std::mutex> lock(m_audioQueueMutex);
				m_audioQueueCv.wait(lock, [this]() {
					return m_audioWorkerStopping || !m_audioQueue.empty();
				});
				if (m_audioWorkerStopping)
				{
					return;
				}

				frame = std::move(m_audioQueue.front());
				m_audioQueue.pop_front();
				while (!m_audioQueue.empty() && combinedFrames < kMaxCombinedAudioFrames)
				{
					const PendingAudioFrame& next = m_audioQueue.front();
					if (next.streamId != frame.streamId
						|| next.sampleRate != frame.sampleRate
						|| next.channels != frame.channels
						|| next.bitsPerSample != frame.bitsPerSample
						|| frame.payload.size() + next.payload.size() > kMaxCombinedAudioBytes)
					{
						break;
					}
					frame.payload.insert(frame.payload.end(), next.payload.begin(), next.payload.end());
					m_audioQueue.pop_front();
					combinedFrames += 1;
				}
			}

			const std::string payload = base64Encode(frame.payload.data(), frame.payload.size());
			std::ostringstream event;
			event << "{\"name\":\"audio_frame\",\"stream_id\":\"" << jsonEscape(frame.streamId)
				  << "\",\"pts\":" << frame.pts
				  << ",\"sample_rate\":" << frame.sampleRate
				  << ",\"channels\":" << frame.channels
				  << ",\"bits_per_sample\":" << frame.bitsPerSample
				  << ",\"payloadBase64\":\"" << payload << "\"}";
			if (m_events.writeAndWait(event.str()))
			{
				m_audioEmitted.fetch_add(combinedFrames);
			}
		}
	}

	void clearSenderLocked()
	{
		m_deviceName.clear();
		m_deviceId.clear();
		m_deviceModel.clear();
		m_deviceOsName.clear();
		m_deviceOsVersion.clear();
		m_deviceOsBuildVersion.clear();
		m_deviceSourceVersion.clear();
		resetGeometryLocked();
	}

	void resetGeometryLocked()
	{
		m_lastSourceWidth = 0;
		m_lastSourceHeight = 0;
		m_lastOutputWidth = 0;
		m_lastOutputHeight = 0;
	}

	LineWriter& m_events;
	LineWriter& m_diagnostics;
	std::mutex m_stateMutex;
	std::string m_sessionId;
	std::string m_streamId;
	std::string m_deviceName;
	std::string m_deviceId;
	std::string m_deviceModel;
	std::string m_deviceOsName;
	std::string m_deviceOsVersion;
	std::string m_deviceOsBuildVersion;
	std::string m_deviceSourceVersion;
	unsigned int m_lastSourceWidth;
	unsigned int m_lastSourceHeight;
	unsigned int m_lastOutputWidth;
	unsigned int m_lastOutputHeight;
	// Where both are needed, m_pairingMutex is taken before m_stateMutex.
	std::mutex m_pairingMutex;
	std::condition_variable m_pairingCv;
	PendingApproval* m_pendingApproval;
	bool m_receiverStopping;
	PairingStage m_pairingStage;
	// Whether the consumer was told about the current correlation.
	bool m_pairingAnnounced;
	PairingCorrelation m_pairing;
	unsigned long long m_pairingGeneration;
	std::vector<std::string> m_trustedDeviceIds;
	std::vector<std::string> m_blockedDeviceIds;
	std::mutex m_videoQueueMutex;
	std::condition_variable m_videoQueueCv;
	std::deque<PendingVideoAccessUnit> m_videoQueue;
	size_t m_videoQueueBytes;
	bool m_videoWorkerStopping;
	bool m_videoDropUntilKeyframe;
	unsigned int m_sampleIndex;
	unsigned long long m_lastPts;
	unsigned int m_lastDuration;
	bool m_hasLastPts;
	std::vector<unsigned char> m_codecConfig;
	std::thread m_videoWorker;
	std::mutex m_audioQueueMutex;
	std::condition_variable m_audioQueueCv;
	std::deque<PendingAudioFrame> m_audioQueue;
	bool m_audioWorkerStopping;
	std::thread m_audioWorker;
	std::atomic<bool> m_sessionActive{false};
	std::atomic<bool> m_statsWorkerStopping;
	std::atomic<unsigned long long> m_videoReceived{0};
	std::atomic<unsigned long long> m_videoFramesReceived{0};
	std::atomic<unsigned long long> m_videoEmitted{0};
	std::atomic<unsigned long long> m_videoDropped{0};
	std::atomic<unsigned long long> m_videoHeaderKeyFlags{0};
	std::atomic<unsigned long long> m_videoIdrAccessUnits{0};
	std::atomic<unsigned long long> m_videoCodecOnlyCallbacks{0};
	std::atomic<unsigned long long> m_videoDuplicateCodecCallbacks{0};
	std::atomic<unsigned long long> m_videoHeaderKeyWithoutIdr{0};
	std::atomic<unsigned long long> m_videoIdrWithoutHeaderKey{0};
	std::atomic<unsigned long long> m_mirrorPauseEvents{0};
	std::atomic<unsigned long long> m_mirrorResumeEvents{0};
	std::atomic<unsigned long long> m_audioReceived{0};
	std::atomic<unsigned long long> m_audioEmitted{0};
	std::atomic<unsigned long long> m_audioDropped{0};
	std::atomic<unsigned long long> m_lastVideoInputTick{0};
	std::atomic<unsigned long long> m_lastAudioInputTick{0};
	std::atomic<unsigned long long> m_lastInvalidAudioDiagnosticTick{0};
	std::atomic<unsigned long long> m_lastMirrorStateDiagnosticTick{0};
	std::atomic<bool> m_mirrorTransportInterrupted{false};
	std::atomic<bool> m_senderPaused{false};
	RateLimiter m_nativeLogEvents;
	std::atomic<unsigned long long> m_nativeLogErrorsSuppressed{0};
	std::thread m_statsWorker;
};

void stopReceiver(MirrorSimCallback& callback, void*& serverHandle, const std::string& reason)
{
	if (!serverHandle)
	{
		return;
	}

	callback.closeApprovals(reason);
	fgServerStop(serverHandle);
	serverHandle = nullptr;
}

void stopSession(MirrorSimCallback& callback, void*& serverHandle)
{
	stopReceiver(callback, serverHandle, "The receiver was stopped.");
	callback.emitDiscontinuity("session_stopped", false);
	callback.clearSession();
}

} // namespace

int main()
{
	g_adapterFinished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	SetConsoleCtrlHandler(handleConsoleControl, TRUE);

	LineWriter events(STD_OUTPUT_HANDLE);
	LineWriter diagnostics(STD_ERROR_HANDLE);
	int exitCode = 0;
	{
		MirrorSimCallback callback(events, diagnostics);
		callback.emitReceiverReady();

		CommandReader reader;
		void* serverHandle = nullptr;
		std::string stopReason = "The receiver input stream closed.";
		std::string line;
		bool running = true;

		while (running && !g_stopRequested.load())
		{
			const CommandReader::Result result = reader.next(line);
			if (result == CommandReader::Result::End)
			{
				break;
			}

			SidecarCommand command;
			if (result == CommandReader::Result::Oversized || !parseCommand(line, command))
			{
				callback.emitReceiverError("invalid_command", "Unsupported or malformed command payload", true);
				continue;
			}

			switch (command.type)
			{
			case SidecarCommandType::StartSession:
				if (!isValidReceiverName(command.receiverName))
				{
					callback.emitReceiverError(
						"invalid_command",
						"The receiver name must be 1 to " + std::to_string(AIRPLAY_NAME_MAX_BYTES)
							+ " bytes of UTF-8 text without control characters.",
						true);
					break;
				}

				// A session that is still open ends first, the way stop_session
				// ends it: its sender must not go on under the new session.
				if (serverHandle)
				{
					stopSession(callback, serverHandle);
				}
				callback.setPendingSession(command.sessionId, command.streamId);
				callback.updateTrustPolicy(command.trustedDeviceIds, command.blockedDeviceIds);
				serverHandle = fgServerStartHeadless(command.receiverName.c_str(), kRaopPort, kAirPlayPort, &callback);
				if (!serverHandle)
				{
					callback.emitStartFailed(fgServerLastStartError());
					exitCode = 1;
					running = false;
				}
				break;
			case SidecarCommandType::StopSession:
				if (serverHandle)
				{
					stopSession(callback, serverHandle);
				}
				break;
			case SidecarCommandType::ConfirmPairingTrust:
				if (!callback.confirmPendingTrust(command.sessionId, command.challengeId))
				{
					callback.emitReceiverError("stale_pairing_approval", "The pairing approval no longer matches the active iPhone request.", true);
				}
				break;
			case SidecarCommandType::CancelPairing:
				if (!callback.cancelPendingTrust(command.sessionId, command.challengeId))
				{
					callback.emitReceiverError("stale_pairing_cancellation", "The pairing cancellation no longer matches the active iPhone request.", true);
				}
				break;
			case SidecarCommandType::RequestKeyframe:
				callback.emitReceiverError("keyframe_request_unsupported", "This receiver build cannot request an IDR frame from the sender.", true);
				break;
			case SidecarCommandType::Shutdown:
				stopReason = "The receiver is shutting down.";
				running = false;
				break;
			default:
				break;
			}
		}

		if (g_stopRequested.load())
		{
			stopReason = "The receiver is shutting down.";
		}
		stopReceiver(callback, serverHandle, stopReason);

		// Closing the writers also releases a media worker that waits for its
		// line, which the destructor of the callback is about to join.
		events.close(std::chrono::milliseconds(kOutputFlushTimeoutMs));
		diagnostics.close(std::chrono::milliseconds(kOutputFlushTimeoutMs));
	}

	SetEvent(g_adapterFinished);
	return exitCode;
}
