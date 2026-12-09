#include "tts.hpp"
#include "serial_sanitize.hpp"

#include <cassert>
#include <iostream>

static void test_parse_speak_command() {
    auto on = parseSpeakCommand("/speak on");
    assert(on.recognized);
    assert(on.enable);

    auto off = parseSpeakCommand(" /SPEAK off ");
    assert(off.recognized);
    assert(!off.enable);

    auto bad = parseSpeakCommand("/speak maybe");
    assert(bad.recognized);
    assert(bad.message == "Usage: /speak on|off");

    auto other = parseSpeakCommand("hello world");
    assert(!other.recognized);
}

static void test_speak_state_behavior() {
    AppConfig cfg;
    cfg.tts_enabled = false;
    SpeakCommandResult res;

    bool handled = applySpeakCommand("/speak on", cfg, res);
    assert(handled);
    assert(cfg.tts_enabled);
    assert(res.message == "[OK] Speech output enabled.");

    handled = applySpeakCommand("/speak off", cfg, res);
    assert(handled);
    assert(!cfg.tts_enabled);
    assert(res.message == "[OK] Speech output disabled.");

    handled = applySpeakCommand("/speak maybe", cfg, res);
    assert(handled);
    assert(!cfg.tts_enabled);
}



static void test_extract_speakable_chunks() {
    std::string pending = "Hello";
    auto chunks = extractSpeakableChunks(pending, false);
    assert(chunks.empty());
    assert(pending == "Hello");

    pending += " world. How are";
    chunks = extractSpeakableChunks(pending, false);
    assert(chunks.size() == 1);
    assert(chunks[0] == "Hello world.");
    assert(pending == " How are");

    pending += " you? Great!";
    chunks = extractSpeakableChunks(pending, false);
    assert(chunks.size() == 2);
    assert(chunks[0] == "How are you?");
    assert(chunks[1] == "Great!");
    assert(pending.empty());

    pending = "Trailing fragment";
    chunks = extractSpeakableChunks(pending, true);
    assert(chunks.size() == 1);
    assert(chunks[0] == "Trailing fragment");
    assert(pending.empty());

    // Decimals, units and versions must not split on the inner '.'
    pending = "It's 6.2deg and 7.3°C. Next sentence.";
    chunks = extractSpeakableChunks(pending, false);
    assert(chunks.size() == 1);
    assert(chunks[0] == "It's 6.2deg and 7.3°C.");
    assert(pending == " Next sentence.");

    chunks = extractSpeakableChunks(pending, true);
    assert(chunks.size() == 1);
    assert(chunks[0] == "Next sentence.");
    assert(pending.empty());

    pending = "Version 1.2.3 is ready. Let's go.";
    chunks = extractSpeakableChunks(pending, false);
    assert(chunks.size() == 1);
    assert(chunks[0] == "Version 1.2.3 is ready.");
    assert(pending == " Let's go.");

    // Streaming: "6." must wait in case "2" arrives next
    pending = "The temperature is 6.";
    chunks = extractSpeakableChunks(pending, false);
    assert(chunks.empty());
    assert(pending == "The temperature is 6.");
    pending += "2 degrees. Done.";
    chunks = extractSpeakableChunks(pending, false);
    assert(chunks.size() == 1);
    assert(chunks[0] == "The temperature is 6.2 degrees.");
    assert(pending == " Done.");

    // A final sentence ending in '.' is flushed on finish
    pending = "All done.";
    chunks = extractSpeakableChunks(pending, true);
    assert(chunks.size() == 1);
    assert(chunks[0] == "All done.");
    assert(pending.empty());
}

static void test_build_payload_and_decode_success() {
    AppConfig cfg;
    cfg.tts_voice = "en-us";
    cfg.tts_speaker = "narrator";
    Json::Value payload = buildTTSRequestPayload("hello", cfg);
    assert(payload["text"].asString() == "hello");
    assert(payload["prompt"].asString() == "hello");
    assert(payload["voice"].asString() == "en-us");
    assert(payload["speaker"].asString() == "narrator");

    cfg.tts_endpoint_url = "http://127.0.0.1:8092/speak";
    assert(buildTTSRequestUrl(cfg) == "http://127.0.0.1:8092/speak?play=0&stream_audio_chunks=1&chunk=0");

    TTSResponseAudio audio;
    std::string err;
    bool ok = decodeBase64AudioResponse(R"({"audio":"aGVsbG8=","content_type":"audio/wav"})", audio, err);
    assert(ok);
    assert(err.empty());
    std::string decoded(audio.audio_bytes.begin(), audio.audio_bytes.end());
    assert(decoded == "hello");
    assert(audio.content_type == "audio/wav");
}

static void test_decode_failure_paths() {
    TTSResponseAudio audio;
    std::string err;

    bool ok = decodeBase64AudioResponse("not-json", audio, err);
    assert(!ok);
    assert(err == "invalid JSON");

    err.clear();
    ok = decodeBase64AudioResponse(R"({"message":"missing"})", audio, err);
    assert(!ok);
    assert(err == "missing audio field");

    err.clear();
    ok = decodeBase64AudioResponse(R"({"data":{"audio_data":"aGVsbG8="}})", audio, err);
    assert(ok);
    assert(std::string(audio.audio_bytes.begin(), audio.audio_bytes.end()) == "hello");

    err.clear();
    ok = decodeBase64AudioResponse(R"({"audio":"%%%"})", audio, err);
    assert(!ok);
    assert(!err.empty());
}


static void test_normalize_speech_text() {
    assert(normalizeSpeechText("It's 6\u00b0C outside.") == "It's 6 degrees Celsius outside.");
    assert(normalizeSpeechText("The high is 21\u00b0 C.") == "The high is 21 degrees Celsius.");
    assert(normalizeSpeechText("70\u00b0F in the shed") == "70 degrees Fahrenheit in the shed");
    assert(normalizeSpeechText("70\u00b0 F") == "70 degrees Fahrenheit");
    assert(normalizeSpeechText("Water boils at 100\u2103") == "Water boils at 100 degrees Celsius");
    assert(normalizeSpeechText("32\u2109 is freezing") == "32 degrees Fahrenheit is freezing");
    assert(normalizeSpeechText("Turn 90\u00b0 left") == "Turn 90 degrees left");
    assert(normalizeSpeechText("6.2\u00b0C tonight") == "6.2 degrees Celsius tonight");
    assert(normalizeSpeechText("It's 6\u00baC") == "It's 6 degrees Celsius");
    // bare masculine ordinal is not treated as a degree symbol
    assert(normalizeSpeechText("It's 6\u00ba outside") == "It's 6\u00ba outside");
    // no symbol, leave alone
    assert(normalizeSpeechText("It's 21C today") == "It's 21C today");
    assert(normalizeSpeechText("Already 6 degrees Celsius") == "Already 6 degrees Celsius");
    // idempotent
    const std::string once = normalizeSpeechText("21\u00b0C");
    assert(once == "21 degrees Celsius");
    assert(normalizeSpeechText(once) == once);
    // payload path uses the same helper
    AppConfig cfg;
    Json::Value payload = buildTTSRequestPayload("The temperature is 7.3\u00b0C.", cfg);
    assert(payload["text"].asString() == "The temperature is 7.3 degrees Celsius.");
    assert(payload["prompt"].asString() == payload["text"].asString());
}


static void test_sentence_split_abbreviations() {
    std::string p = "Dr. Smith is here. J. Smith too. Call at 9 p.m. on Friday. The U.K. is wet. It rained, e.g. today. Version 3.5 is out.";
    auto c = extractSpeakableChunks(p, true);
    assert(c.size() == 6);
    assert(c[0] == "Dr. Smith is here.");
    assert(c[1] == "J. Smith too.");
    assert(c[2] == "Call at 9 p.m. on Friday.");
    assert(c[3] == "The U.K. is wet.");
    assert(c[4] == "It rained, e.g. today.");
    assert(c[5] == "Version 3.5 is out.");

    // "p.m." ending a sentence when a capital follows
    p = "It starts at 9 p.m. Then it ends.";
    c = extractSpeakableChunks(p, true);
    assert(c.size() == 2);
    assert(c[0] == "It starts at 9 p.m.");

    // Streaming: a dotted abbreviation waits for the next word
    p = "Starts at 9 p.m. ";
    c = extractSpeakableChunks(p, false);
    assert(c.empty());
    p += "on Friday. Next.";
    c = extractSpeakableChunks(p, false);
    assert(c.size() == 1);
    assert(c[0] == "Starts at 9 p.m. on Friday.");

    // A long sentence is never split
    std::string longs = "Today, BBC iPlayer has a lot of films available, ITVX has more, Channel 4 has even more and Channel 5 has some upcoming this week, including several that run well past midnight on Friday and Saturday nights.";
    p = longs + " Done.";
    c = extractSpeakableChunks(p, true);
    assert(c.size() == 2);
    assert(c[0] == longs);
}


static void test_streaming_player_lifecycle() {
    // Many back-to-back turns against an unreachable endpoint: threads must start, drain and
    // join cleanly, whether a turn is finished explicitly or simply destroyed (interrupted).
    AppConfig cfg;
    cfg.tts_enabled = true;
    cfg.tts_endpoint_url = "http://127.0.0.1:1/speak";
    cfg.tts_timeout_seconds = 2;
    for (int turn = 0; turn < 6; ++turn) {
        StreamingTTSPlayer player(cfg);
        player.pushText("Dr. Smith says it is 7.3\u00b0C. Next one! And ");
        player.pushText("a last bit");
        if (turn % 2 == 0) player.finish();
    }
    cfg.tts_enabled = false;
    {
        StreamingTTSPlayer player(cfg);
        player.pushText("Silent.");
        player.finish();
    }
}

static void test_sanitize_for_serial_currency() {
    assert(sanitize_for_serial("net loss of \xC2\xA3" "160.09") == "net loss of GBP 160.09");
    assert(sanitize_for_serial("cost \xE2\x82\xAC" "5") == "cost EUR 5");
    assert(sanitize_for_serial("$5 and 100%") == "$5 and 100%");
    assert(sanitize_for_serial("it\xE2\x80\x99s") == "it's");
    assert(sanitize_for_serial("\x1b[31mred\x1b[0m \xC2\xA3" "1") == "red GBP 1");
    assert(sanitize_for_serial("caf\xC3\xA9") == "caf??");
    assert(sanitize_for_serial("end \xC2") == "end ?");
    assert(sanitize_for_serial("\xC2\xA3") == "GBP ");
}

static void test_sanitize_for_serial_degrees_and_typography() {
    assert(sanitize_for_serial("a high of 13\xC2\xB0" "C and a low of 5\xC2\xB0" "C")
           == "a high of 13 C and a low of 5 C");
    assert(sanitize_for_serial("70\xC2\xB0" "F") == "70 F");
    assert(sanitize_for_serial("13\xC2\xB0" "c") == "13 c");
    assert(sanitize_for_serial("7.3\xC2\xB0 tonight") == "7.3 deg tonight");
    assert(sanitize_for_serial("\xC2\xB0") == " deg");
    assert(sanitize_for_serial("21\xE2\x84\x83") == "21 C");
    assert(sanitize_for_serial("70\xE2\x84\x89") == "70 F");
    assert(sanitize_for_serial("13\xC2\xBA" "C") == "13 C");
    assert(sanitize_for_serial("10\xE2\x80\x93" "12") == "10-12");
    assert(sanitize_for_serial("wait\xE2\x80\x94no") == "wait-no");
    assert(sanitize_for_serial("wait\xE2\x80\xA6") == "wait...");
    assert(sanitize_for_serial("a\xC2\xA0" "b") == "a b");
    assert(sanitize_for_serial("2\xC3\x97" "3") == "2x3");
    assert(sanitize_for_serial("\xC2\xBD cup") == "1/2 cup");
    assert(sanitize_for_serial("\xC2\xBC+\xC2\xBE") == "1/4+3/4");
    assert(sanitize_for_serial("\xC2\xB1" "1") == "+/-1");
}

void run_tts_tests() {
    test_parse_speak_command();
    test_speak_state_behavior();
    test_extract_speakable_chunks();
    test_build_payload_and_decode_success();
    test_decode_failure_paths();
    test_normalize_speech_text();
    test_sentence_split_abbreviations();
    test_streaming_player_lifecycle();
    test_sanitize_for_serial_currency();
    test_sanitize_for_serial_degrees_and_typography();
    std::cout << "tts_tests passed\n";
}
