import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import net.badlion.client.ChangedWrapper;
import net.badlion.client.Wrapper;

/**
 * Plays the client against the real blunlock.dll: calls the Wrapper's native methods as the game does and checks what
 * comes back, what reached the server, and what was saved.
 *
 * <p>{@code AgentTest <scenario> <data folder> <junit.xml>}, one JVM per scenario: a launch is part of what is tested.
 * test.ps1 starts them with the agent in JAVA_TOOL_OPTIONS, as launch.bat does.
 */
public final class AgentTest {
    private static final String SUCCESS = "{\"success\":true,\"error\":\"\"}";
    private static final String STORE = "{\"cosmetics\":[{\"cosmeticId\":1,\"cosmeticType\":\"CAPE\","
        + "\"cosmeticData\":{\"hot_cosmetic\":false},\"product_id\":11,\"name\":\"Store cape\"}],"
        + "\"latestProductIds\":[11]}";
    private static final String OWNED = "{\"cosmetics\":[{\"cosmeticId\":900,\"cosmeticType\":\"HAT\","
        + "\"cosmeticData\":{},\"active\":true,\"globalData\":{},\"mine\":true}]}";
    /** Longer than any fixed allowance per item: settings have no limit. */
    private static final String LONG = "x".repeat(20000);

    private final Map<String, Test> tests = new LinkedHashMap<>();
    private final Path data;
    private final Wrapper wrapper = new Wrapper();

    private interface Test {
        void run() throws Exception;
    }

    private AgentTest(Path data) {
        this.data = data;
        FakeServer.answers.put("getStoreItems", STORE);
        FakeServer.answers.put("getAvailableCosmetics", OWNED);
        FakeServer.answers.put("getWebPermissions", "{\"permissions\":[\"view\"],\"rank\":\"none\"}");
        FakeServer.answers.put("getMenu", "{\"menu\":1}");
        for (String method : List.of("enableCosmetic", "disableCosmetic", "enableCosmeticsBulk", "disableCosmeticBulk",
            "updateCosmetic")) {
            FakeServer.answers.put(method, "{\"success\":false,\"error\":\"not owned\"}");
        }
    }

    public static void main(String[] args) throws Exception {
        System.loadLibrary("fake_server");
        AgentTest test = new AgentTest(Path.of(args[1]));
        switch (args[0]) {
            case "without-agent":
                test.withoutAgent();
                break;
            case "first-launch":
                test.firstLaunch();
                break;
            case "second-launch":
                test.secondLaunch();
                break;
            case "server-down":
                test.serverDown();
                break;
            case "server-throws":
                test.serverThrows();
                break;
            case "no-game-data":
                test.noGameData();
                break;
            case "changed-client":
                test.changedClient();
                break;
            default:
                throw new IllegalArgumentException(args[0]);
        }
        System.exit(test.run(args[0], Path.of(args[2])) ? 0 : 1);
    }

    // ---- scenarios ------------------------------------------------------------------------------------------------

    /** The same calls with no agent: proves the fake refuses them, so the other scenarios pass because of the agent. */
    private void withoutAgent() {
        tests.put("the server's own answers come through", () -> {
            equal(STORE, wrapper.getStoreItems());
            equal(OWNED, wrapper.getAvailableCosmetics("{}"));
            check(wrapper.enableCosmetic("{\"cosmeticId\":1,\"type\":\"CAPE\"}").contains("not owned"));
            check(!wrapper.isPremium());
        });
    }

    private void firstLaunch() {
        tests.put("the store registers the full catalog", () -> {
            Map<String, Object> store = object(wrapper.getStoreItems());
            List<Map<String, Object>> items = cosmetics(store);
            equal("Store cape", only(items, 1, "CAPE").get("name"));
            equal("Ünïcode cape", only(items, 2, "CAPE").get("name"));
            only(items, 1, "PET");
            check(find(items, 5, "BOOTS").isEmpty());
            equal(List.of(11.0), store.get("latestProductIds"));
        });
        tests.put("every cosmetic is owned and none is worn", () -> {
            List<Map<String, Object>> items = available();
            for (String key : List.of("1 CAPE", "2 CAPE", "1 PET", "53 PET", "7 MASK", "8 HAT", "900 HAT")) {
                String[] parts = key.split(" ");
                only(items, Integer.parseInt(parts[0]), parts[1]);
            }
            equal(true, only(items, 900, "HAT").get("mine"));
            equal(List.of(), active(items));
        });
        tests.put("premium is on", () -> {
            check(wrapper.isPremium());
            check(wrapper.getPermissions().containsAll(List.of("view", "user", "insider", "premiumplus")));
            available();
            equal(4, wrapper.getPermissions().size());
            Map<String, Object> answer = object(wrapper.getWebPermissions());
            equal(List.of("insider", "premiumplus", "view"), answer.get("permissions"));
            equal("none", answer.get("rank"));
        });
        tests.put("permissions already granted, empty or missing", () -> {
            String granted = "{\"permissions\":[\"insider\"]}";
            FakeServer.answers.put("getWebPermissions", granted);
            equal(granted, wrapper.getWebPermissions());
            FakeServer.answers.put("getWebPermissions", "{\"permissions\":[]}");
            equal(List.of("insider", "premiumplus"), object(wrapper.getWebPermissions()).get("permissions"));
            FakeServer.answers.put("getWebPermissions", null);
            check(((List<?>) object(wrapper.getWebPermissions()).get("permissions")).contains("premiumplus"));
        });
        tests.put("a permissions list that can't change is left alone", () -> {
            wrapper.setPermissions(Collections.unmodifiableList(new ArrayList<>(List.of("view"))));
            available();
            equal(List.of("view"), wrapper.getPermissions());
            wrapper.setPermissions(null);
            available();
        });
        tests.put("equipping replaces the item of that type", () -> {
            equal(SUCCESS, wrapper.enableCosmetic("{\"cosmeticId\":1,\"type\":\"CAPE\"}"));
            equal(SUCCESS, wrapper.enableCosmetic("{\"cosmeticId\":2,\"type\":\"CAPE\"}"));
            equal(SUCCESS, wrapper.enableCosmetic("{\"cosmeticId\":53,\"type\":\"PET\"}"));
            equal(SUCCESS, wrapper.enableCosmetic("{\"cosmeticId\":7,\"type\":\"MASK\"}"));
            equal(List.of("2 CAPE", "53 PET", "7 MASK"), active(available()));
        });
        tests.put("unequipping is by type", () -> {
            equal(SUCCESS, wrapper.disableCosmetic("{\"cosmeticType\":\"MASK\"}"));
            equal(List.of("2 CAPE", "53 PET"), active(available()));
            wrapper.enableCosmetic("{\"cosmeticId\":7,\"type\":\"MASK\"}");
            wrapper.disableCosmetic("{\"cosmeticId\":7,\"cosmeticType\":\"MASK\"}");
            equal(List.of("2 CAPE", "53 PET"), active(available()));
        });
        tests.put("bulk changes carry only ids", () -> {
            equal(SUCCESS, wrapper.enableCosmeticsBulk("[{\"cosmeticId\":8},{\"cosmeticId\":7}]"));
            equal(List.of("2 CAPE", "53 PET", "7 MASK", "8 HAT"), active(available()));
            equal(SUCCESS, wrapper.disableCosmeticBulk("[{\"cosmeticId\":7},{\"cosmeticId\":8}]"));
            equal(List.of("2 CAPE", "53 PET"), active(available()));
        });
        tests.put("settings are applied, however long", () -> {
            equal(SUCCESS, wrapper.updateCosmetic("{\"cosmetic\":53,\"type\":\"PET\",\"delete\":false,"
                + "\"extra_data\":{\"petData\":\"{\\\"petName\\\":\\\"" + LONG + "\\\"}\",\"color\":-1}}"));
            equal(SUCCESS, wrapper.updateCosmetic("{\"cosmetic\":-1,\"type\":\"CAPE\",\"delete\":false,"
                + "\"extra_data\":{\"cloakRenderType\":\"WAVY\"}}"));
            checkSettings();
        });
        tests.put("missing arguments change nothing", () -> {
            equal(SUCCESS, wrapper.enableCosmetic(null));
            equal(SUCCESS, wrapper.disableCosmetic(null));
            equal(SUCCESS, wrapper.enableCosmeticsBulk(null));
            equal(SUCCESS, wrapper.disableCosmeticBulk(null));
            equal(SUCCESS, wrapper.updateCosmetic(null));
            equal(SUCCESS, wrapper.enableCosmetic("{}"));
            equal(SUCCESS, wrapper.disableCosmetic("{}"));
            equal(List.of("2 CAPE", "53 PET"), active(available()));
        });
        tests.put("other native methods are left alone", () -> equal("{\"menu\":1}", wrapper.getMenu("{}")));
        tests.put("no change reaches the server", () -> {
            for (String method : List.of("enableCosmetic", "disableCosmetic", "enableCosmeticsBulk",
                "disableCosmeticBulk", "updateCosmetic")) {
                check(!FakeServer.calls.contains(method), method);
            }
        });
        tests.put("the folder holds what was equipped, set and dumped", () -> {
            equal(List.of("2 CAPE", "53 PET"), Files.readAllLines(data.resolve("equipped.txt")).stream().sorted().toList());
            check(Files.exists(data.resolve("settings/id_53__PET.json")));
            check(Files.exists(data.resolve("settings/type_CAPE.json")));
            equal("{\"cosmeticId\":5,\"name\":\"Test boots\"}", Files.readString(data.resolve("dumps/BOOTS/5.json")));
            equal(OWNED, Files.readString(data.resolve("real_latest.json")));
            String log = Files.readString(data.resolve("_unlock.log"));
            for (String method : List.of("getStoreItems", "getAvailableCosmetics", "getWebPermissions",
                "enableCosmetic", "disableCosmetic", "updateCosmetic", "enableCosmeticsBulk", "disableCosmeticBulk")) {
                check(log.contains("hooked " + method), method);
            }
            check(!log.contains("hooked getMenu"));
        });
    }

    /** The next launch, in the folder the first one left. The game asks for the cosmetics before the store here. */
    private void secondLaunch() {
        tests.put("what was worn and set comes back", () -> {
            equal(List.of("2 CAPE", "53 PET"), active(available()));
            checkSettings();
        });
        tests.put("the store still answers whole", () -> {
            only(cosmetics(object(wrapper.getStoreItems())), 53, "PET");
        });
        tests.put("the log says what was restored", () -> check(Files.readString(data.resolve("_unlock.log"))
            .contains("2 equipped, 2 settings restored")));
    }

    private void serverDown() {
        FakeServer.answers.replaceAll((method, answer) -> FakeServer.RATE_LIMITED);
        tests.put("everything is still owned when the server refuses", () -> {
            only(available(), 1, "CAPE");
            wrapper.enableCosmetic("{\"cosmeticId\":1,\"type\":\"CAPE\"}");
            equal(List.of("1 CAPE"), active(available()));
        });
        tests.put("the store's refusal is passed on", () ->
            equal(FakeServer.RATE_LIMITED, wrapper.getStoreItems()));
        tests.put("everything is still owned when nothing answers", () -> {
            FakeServer.answers.clear();
            equal(List.of("1 CAPE"), active(available()));
            equal(null, wrapper.getStoreItems());
            check(wrapper.getWebPermissions().contains("premiumplus"));
        });
        tests.put("the store is asked again once the server answers", () -> {
            FakeServer.answers.put("getStoreItems", STORE);
            equal("Store cape", only(available(), 1, "CAPE").get("name"));
        });
    }

    private void serverThrows() {
        FakeServer.broken = true;
        tests.put("the cosmetics and permissions are answered anyway", () -> {
            only(available(), 1, "CAPE");
            check(wrapper.getWebPermissions().contains("premiumplus"));
        });
        tests.put("the store's own exception reaches the client", () -> {
            try {
                wrapper.getStoreItems();
            } catch (IllegalStateException expected) {
                return;
            }
            check(false, "nothing thrown");
        });
    }

    /** cosmetics.json isn't where it was: only what the server lists is left. */
    private void noGameData() {
        tests.put("the server's own answers come through", () -> {
            equal(OWNED, wrapper.getAvailableCosmetics("{}"));
            equal(STORE, wrapper.getStoreItems());
        });
        tests.put("the store's items are owned once the client asked for them", () -> {
            List<Map<String, Object>> items = available();
            only(items, 1, "CAPE");
            only(items, 900, "HAT");
            equal(2, items.size());
        });
    }

    private void changedClient() {
        tests.put("missing fields don't stop the rest", () -> {
            ChangedWrapper changed = new ChangedWrapper();
            only(cosmetics(object(changed.getAvailableCosmetics("{}"))), 1, "PET");
            check(changed.getWebPermissions().contains("premiumplus"));
        });
    }

    // ---- helpers --------------------------------------------------------------------------------------------------

    /** Settings are read from globalData by some types and from cosmeticData by others, so they have to be in both. */
    private void checkSettings() {
        List<Map<String, Object>> items = available();
        for (String place : List.of("globalData", "cosmeticData")) {
            Map<?, ?> pet = (Map<?, ?>) only(items, 53, "PET").get(place);
            equal("{\"petName\":\"" + LONG + "\"}", pet.get("petData"));
            equal(-1.0, pet.get("color"));
            equal("WAVY", ((Map<?, ?>) only(items, 2, "CAPE").get(place)).get("cloakRenderType"));
        }
    }

    private List<Map<String, Object>> available() {
        return cosmetics(object(wrapper.getAvailableCosmetics("{}")));
    }

    @SuppressWarnings("unchecked")
    private static Map<String, Object> object(String json) {
        return (Map<String, Object>) Json.parse(json);
    }

    @SuppressWarnings("unchecked")
    private static List<Map<String, Object>> cosmetics(Map<String, Object> answer) {
        return (List<Map<String, Object>>) answer.get("cosmetics");
    }

    private static List<Map<String, Object>> find(List<Map<String, Object>> items, int id, String type) {
        return items.stream().filter(i -> i.get("cosmeticId").equals((double) id) && i.get("cosmeticType").equals(type))
            .toList();
    }

    private static Map<String, Object> only(List<Map<String, Object>> items, int id, String type) {
        List<Map<String, Object>> found = find(items, id, type);
        check(found.size() == 1, id + " " + type + " is there " + found.size() + " times");
        return found.get(0);
    }

    private static List<String> active(List<Map<String, Object>> items) {
        return items.stream().filter(i -> Boolean.TRUE.equals(i.get("active")))
            .map(i -> ((Double) i.get("cosmeticId")).intValue() + " " + i.get("cosmeticType")).sorted().toList();
    }

    private static void check(boolean ok) {
        check(ok, "check failed");
    }

    private static void check(boolean ok, String what) {
        if (!ok) {
            throw new AssertionError(what);
        }
    }

    private static void equal(Object expected, Object actual) {
        if (expected == null ? actual != null : !expected.equals(actual)) {
            throw new AssertionError("expected " + shorten(expected) + " but was " + shorten(actual));
        }
    }

    private static String shorten(Object value) {
        String text = String.valueOf(value);
        return text.length() > 500 ? text.substring(0, 500) + "..." : text;
    }

    private boolean run(String scenario, Path junit) throws IOException {
        StringBuilder cases = new StringBuilder();
        int failed = 0;
        for (Map.Entry<String, Test> test : tests.entrySet()) {
            String failure = null;
            try {
                test.getValue().run();
            } catch (Throwable t) {
                StringWriter trace = new StringWriter();
                t.printStackTrace(new PrintWriter(trace));
                failure = trace.toString();
                failed++;
            }
            System.out.println((failure == null ? "ok      " : "FAILED  ") + scenario + ": " + test.getKey());
            cases.append("  <testcase classname=\"agent.").append(scenario).append("\" name=\"")
                .append(xml(test.getKey())).append("\">");
            if (failure != null) {
                System.out.println(failure);
                cases.append("<failure message=\"").append(xml(failure.lines().findFirst().orElse(""))).append("\">")
                    .append(xml(failure)).append("</failure>");
            }
            cases.append("</testcase>\n");
        }
        Files.write(junit, ("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuite name=\"agent." + scenario
            + "\" tests=\"" + tests.size() + "\" failures=\"" + failed + "\">\n" + cases + "</testsuite>\n")
            .getBytes(StandardCharsets.UTF_8));
        return failed == 0;
    }

    private static String xml(String text) {
        return text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace("\"", "&quot;");
    }
}
