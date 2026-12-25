package net.badlion.client;

/** The Wrapper after a Badlion update that dropped the fields the agent looks for. */
public class ChangedWrapper {
    public native String getAvailableCosmetics(String arg);

    public native String getWebPermissions();
}
