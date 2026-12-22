var configCleanupDone = false;

function isChineseUi()
{
    if (typeof gui === "undefined" || !gui)
        return false;
    var nextText = gui.defaultButtonText(buttons.NextButton) || "";
    var finishText = gui.defaultButtonText(buttons.FinishButton) || "";
    return nextText.indexOf("下一步") >= 0 || finishText.indexOf("完成") >= 0;
}

function envMosaicraftDir(varName)
{
    var base = installer.environmentVariable(varName);
    if (!base)
        return "";
    var normalized = installer.fromNativeSeparators(base);
    while (normalized.length > 1 && normalized.charAt(normalized.length - 1) === "/")
        normalized = normalized.slice(0, -1);
    return normalized ? normalized + "/Mosaicraft" : "";
}

function userConfigDir()
{
    return envMosaicraftDir("APPDATA");
}

function localCacheDir()
{
    return envMosaicraftDir("LOCALAPPDATA");
}

function removeWhitelistedFiles(dir, files)
{
    if (!dir)
        return;
    for (var i = 0; i < files.length; ++i) {
        var path = dir + "/" + files[i];
        if (installer.fileExists(path))
            installer.performOperation("Delete", [path]);
    }
    installer.performOperation("Rmdir", [dir]);
}

function removeUserConfigFiles()
{
    if (configCleanupDone)
        return;
    configCleanupDone = true;

    var configDir = userConfigDir();
    removeWhitelistedFiles(configDir, [
        "Mosaicraft Desktop.ini",
        "Mosaicraft Desktop.ini.lock",
        "libraries.json",
        "libraries.json.lock",
        "desktop-task-history.sqlite3",
        "desktop-task-history.sqlite3-wal",
        "desktop-task-history.sqlite3-shm",
        "desktop-task-history.sqlite3-journal"
    ]);

    var localDir = localCacheDir();
    if (localDir && localDir.toLowerCase() !== configDir.toLowerCase()) {
        removeWhitelistedFiles(localDir, [
            "cuda-crop-tuning.sqlite3",
            "cuda-crop-tuning.sqlite3-wal",
            "cuda-crop-tuning.sqlite3-shm",
            "cuda-crop-tuning.sqlite3-journal"
        ]);
    }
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
    var localDir = localCacheDir();
    var nativeConfigDir = configDir ? installer.toNativeSeparators(configDir) : "%APPDATA%\\Mosaicraft";
    var nativeLocalDir = localDir ? installer.toNativeSeparators(localDir) : "%LOCALAPPDATA%\\Mosaicraft";
    var title = zh ? "Mosaicraft Desktop 卸载" : "Mosaicraft Desktop Uninstall";
    var message = zh
        ? "是否同时删除用户配置文件和本地缓存？\n\n" +
          "选择“是”将删除应用设置、已登记图库列表、任务历史（" + nativeConfigDir + "）以及 CUDA 智能裁剪调优缓存（" + nativeLocalDir + "）。\n" +
          "素材图库和工程文件将被保留。"
        : "Do you also want to delete user configuration files and local cache?\n\n" +
          "Choosing Yes removes application settings, the registered library list, task history (" + nativeConfigDir + "), and the CUDA smart-crop tuning cache (" + nativeLocalDir + ").\n" +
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
