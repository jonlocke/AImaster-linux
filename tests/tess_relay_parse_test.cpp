// Parser test for the Tess/Helena relay (no network). Build: see Makefile target tess_relay_parse_test.
#include "tess_relay.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

static int failures = 0, checks = 0;

static void expect(const std::string& line, bool want_routed, const std::string& want_target = "", const std::string& want_text = "") {
    TessRelayPlan plan;
    const bool routed = tessRelayParse(line, plan);
    ++checks;
    bool ok = routed == want_routed;
    if (ok && routed && !want_target.empty()) ok = plan.target == want_target;
    if (ok && routed && !want_text.empty()) ok = plan.text == want_text;
    if (!ok) {
        ++failures;
        std::printf("FAIL: \"%s\" routed=%d target=%s text=\"%s\"\n", line.c_str(), routed ? 1 : 0, plan.target.c_str(), plan.text.c_str());
    } else {
        std::printf("ok:   \"%s\" -> %s\n", line.c_str(), routed ? plan.target.c_str() : "(Sam)");
    }
}

int main() {
    const char* conf = "/tmp/tess_relay_parse_test.conf";
    { std::ofstream f(conf); f << "enabled=true\nurl=http://127.0.0.1:9\n"; }
    setenv("TESS_RELAY_CONF", conf, 1);

    // existing prefix commands keep working
    expect("Ask Tess how the game is coming along", true, "tess");
    expect("ask Helena what she thinks", true, "helena");
    // mention anywhere routes to that persona
    expect("How is tess doing", true, "tess", "How is tess doing");
    expect("How is Tess doing?", true, "tess", "How is Tess doing?");
    expect("Sam, how is Tess getting on with the game?", true, "tess", "how is Tess getting on with the game?");
    expect("What did Helena say about the printer", true, "helena");
    expect("Is Liz around", true, "helena");
    expect("How is Tess's game going", true, "tess");
    expect("please tell me how tess is doing", true, "tess");
    // none, or two different personas, stays with Sam
    expect("How are you doing", false);
    expect("What is the weather", false);
    expect("Compare Tess and Helena", false);
    expect("Tessellation is a maths word", false);
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
