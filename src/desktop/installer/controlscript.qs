var configCleanupDone = false;

function isChineseUi()
{
    if (typeof gui === "undefined" || !gui)
        return false;
    var nextText = gui.defaultButtonText(buttons.NextButton) || "";
    var finishText = gui.defaultButtonText(buttons.FinishButton) || "";
    return nextText.indexOf("下一步") >= 0 || finishText.indexOf("完成") >= 0;
}

function userConfigDir()
{
    var appData = installer.environmentVariable("APPDATA");
    if (!appData)
        return "";
    var normalized = installer.fromNativeSeparators(appData);
    while (normalized.length > 1 && normalized.charAt(normalized.length - 1) === "/")
        normalized = normalized.slice(0, -1);
    return normalized ? normalized + "/Mosaicraft" : "";
}

function removeUserConfigFiles()
{
    if (configCleanupDone)
        return;
    configCleanupDone = true;

    var configDir = userConfigDir();
    if (!configDir)
        return;

    var configFiles = [
        "Mosaicraft Desktop.ini",
        "Mosaicraft Desktop.ini.lock",
        "libraries.json",
        "libraries.json.lock",
        "desktop-task-history.sqlite3",
        "desktop-task-history.sqlite3-wal",
        "desktop-task-history.sqlite3-shm",
        "desktop-task-history.sqlite3-journal"
    ];
    for (var i = 0; i < configFiles.length; ++i) {
        var path = configDir + "/" + configFiles[i];
        if (installer.fileExists(path))
            installer.performOperation("Delete", [path]);
    }
    installer.performOperation("Rmdir", [configDir]);
}

function onUninstallationFinished()
{
    if (!installer.isUninstaller() || installer.status != QInstaller.Success)
        return;

    if (installer.isCommandLineInstance()) {
        if (installer.value("RemoveUserConfig", "false") === "true")
            removeUserConfigFiles();
        return;
    }

    var zh = isChineseUi();
    var configDir = userConfigDir();
    var nativeDir = configDir ? installer.toNativeSeparators(configDir) : "%APPDATA%\\Mosaicraft";
    var title = zh ? "Mosaicraft Desktop 卸载" : "Mosaicraft Desktop Uninstall";
    var message = zh
        ? "是否同时删除用户配置文件？\n\n" +
          "选择“是”将删除应用设置、已登记图库列表和任务历史（" + nativeDir + "）。\n" +
          "素材图库和工程文件将被保留。"
        : "Do you also want to delete user configuration files?\n\n" +
          "Choosing Yes removes application settings, the registered library list, and task history (" + nativeDir + ").\n" +
          "Tile libraries and project files are kept.";
    var answer = QMessageBox.question("removeUserConfig", title, message,
                                      QMessageBox.Yes | QMessageBox.No, QMessageBox.No);
    if (answer == QMessageBox.Yes)
        removeUserConfigFiles();
}

function Controller()
{
    installer.uninstallationFinished.connect(onUninstallationFinished);
}
