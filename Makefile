CXX = g++
CXXFLAGS = -Wall -Wno-psabi -std=c++17 -Iinclude -I/usr/include/poppler/cpp -I/usr/include/jsoncpp
LDFLAGS = -lserialport -ljsoncpp -lcurl -lreadline -lpoppler-cpp -ltesseract -ldl

TARGET = AImaster

# Track header dependencies so changing a header (e.g. include/tts.hpp) rebuilds every
# object that includes it. Without this a stale object can disagree on a class layout.
DEPFLAGS = -MMD -MP

OBJS = \
  src/utils.o \
  src/main.o \
  src/config_loader.o \
  src/serial_handler.o \
  src/chat_provider.o \
  src/tool_prompting.o \
  src/tool_plugins.o \
  src/hid_button.o \
  src/ollama_client.o \
  src/linux_integrations.o \
  src/tts.o \
  src/rag_session.o \
  src/rag_adapter.o \
  src/rag_int_bridge.o \
  src/command_exec.o \
  src/incoming_api.o \
  src/answer_filter.o \
  src/tess_relay.o \
  src/wake_detector.o \
  src/wakeword.o \
  src/rag_state.o 

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDFLAGS)

# Generic compile rule for any src/*.cpp -> src/*.o
src/%.o: src/%.cpp
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TEST_OBJS) $(TARGET) $(TEST_TARGET)

TEST_TARGET = chat_provider_tests
TEST_OBJS = src/chat_provider.o src/config_loader.o src/tool_prompting.o src/tool_plugins.o src/tts.o tests/chat_provider_tests.o tests/tts_tests.o

$(TEST_TARGET): $(TEST_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(TEST_OBJS) -ljsoncpp -lcurl

tests/%.o: tests/%.cpp
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Feeds WAV files through the wake word detector without the mic.
WAKE_TEST = wake_selftest
$(WAKE_TEST): src/wake_detector.o tests/wake_selftest.o
	$(CXX) $(CXXFLAGS) -o $@ src/wake_detector.o tests/wake_selftest.o -ljsoncpp -ldl
-include tests/wake_selftest.d

test: $(TEST_TARGET)
	./$(TEST_TARGET)

-include $(OBJS:.o=.d) $(TEST_OBJS:.o=.d)

# Parser test for the Tess/Helena relay (mention-anywhere routing). Run: make tess_relay_parse_test && ./tess_relay_parse_test
RELAY_TEST = tess_relay_parse_test
$(RELAY_TEST): src/tess_relay.o tests/tess_relay_parse_test.o
	$(CXX) $(CXXFLAGS) -o $@ src/tess_relay.o tests/tess_relay_parse_test.o -ljsoncpp -lcurl
