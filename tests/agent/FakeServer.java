import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** What Badlion's server answers, and every call that reached it. fake_server.c calls {@link #answer}. */
public final class FakeServer {
    static final String RATE_LIMITED = "{\"success\":false,\"error\":\"rate_limited\"}";

    static final Map<String, String> answers = new HashMap<>();
    static final List<String> calls = new ArrayList<>();
    static boolean broken;

    private FakeServer() {
    }

    static String answer(String method, String arg) {
        calls.add(method);
        if (broken) {
            throw new IllegalStateException("fake server is broken");
        }
        return answers.get(method);
    }
}
