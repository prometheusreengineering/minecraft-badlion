package net.badlion.client;

import java.util.ArrayList;
import java.util.List;

/**
 * Stands in for Badlion's class of this name: the native methods the agent hooks, one it must leave alone (getMenu),
 * and the two fields it changes. The real one is encrypted and only loads under Badlion's launcher.
 */
public class Wrapper {
    private boolean premium;
    private List<String> permissions = new ArrayList<>(List.of("view", "user"));

    public native String getAvailableCosmetics(String arg);

    public native String getStoreItems();

    public native String getWebPermissions();

    public native String enableCosmetic(String arg);

    public native String disableCosmetic(String arg);

    public native String enableCosmeticsBulk(String arg);

    public native String disableCosmeticBulk(String arg);

    public native String updateCosmetic(String arg);

    public native String getMenu(String arg);

    public boolean isPremium() {
        return premium;
    }

    public List<String> getPermissions() {
        return permissions;
    }

    public void setPermissions(List<String> permissions) {
        this.permissions = permissions;
    }
}
