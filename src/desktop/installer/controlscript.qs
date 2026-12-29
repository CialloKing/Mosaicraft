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
    return /^(?:[a-z]:\/|\/\/)/i.test(normalized) ? normalized + "/Mosaicraft" : "";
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

function sqliteFiles(name)
{
    return [name, name + "-wal", name + "-shm", name + "-journal"];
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
        "libraries.json.lock"
    ].concat(sqliteFiles("desktop-task-history.sqlite3")));

    removeWhitelistedFiles(localCacheDir(), sqliteFiles("webui-task-history.sqlite3")
        .concat(sqliteFiles("cuda-crop-tuning.sqlite3")));
}

function onUninstallationStarted()
{
    // Only a full uninstall should offer to undo the machine-wide change. Updates also undo component operations.
    if (!installer.isUninstaller())
        return;

    var cli = installer.isCommandLineInstance();
    var zh = !cli && isChineseUi();
    var title = zh ? "Windows AVIF 属性处理器" : "Windows AVIF property handler";
    function run(action) {
        var result = installer.execute("@ifw_app_dir@/MosaicraftAvifHandler.exe", [action]);
        return result && result.length === 2 ? result[1] : -1;
    }
    function warn(message) {
        if (cli)
            console.warn(message);
        else
            QMessageBox.warning("avifHandlerWarning", title, message, QMessageBox.Ok);
    }

    var status = run("status");
    if (status === 0)
        return;
    if (status !== 1058) { // ERROR_SERVICE_DISABLED means a valid backup and no active handler.
        warn(zh ? "AVIF 注册项冲突或无法验证备份，已保留现状。错误码 " + status
                : "Conflicting or unverifiable AVIF handler registration. No change was made. Code " + status);
        return;
    }
    if (cli) {
        if (installer.value("RestoreAvifHandler", "false") !== "true") {
            console.warn("The AVIF property handler remains disabled for all users. Run Set-AvifPropertyHandler.ps1 Restore from a Mosaicraft package to restore it.");
            return;
        }
    } else {
        var message = zh
            ? "检测到 Mosaicraft 禁用的 AVIF 属性处理器。是否为本机所有用户恢复？\n\n选择“否”会保留备份，卸载后处理器仍处于禁用状态。"
            : "Restore the AVIF property handler disabled by Mosaicraft for all users?\n\nChoosing No keeps the backup and leaves the handler disabled after uninstall.";
        if (QMessageBox.question("restoreAvifHandler", title, message, QMessageBox.Yes | QMessageBox.No,
                                 QMessageBox.Yes) !== QMessageBox.Yes)
            return;
    }

    if (run(cli ? "restore" : "restore-interactive") !== 0 || run("status") !== 0)
        warn(zh ? "未能恢复 AVIF 属性处理器。可在 Mosaicraft 便携包中以管理员身份运行 Set-AvifPropertyHandler.ps1 Restore 重试。"
                : "Could not restore the AVIF property handler. Run Set-AvifPropertyHandler.ps1 Restore as administrator from a Mosaicraft package.");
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
          "选择“是”将删除应用设置、已登记图库列表、桌面任务历史（" + nativeConfigDir + "）以及 Web UI 任务历史和 CUDA 智能裁剪调优缓存（" + nativeLocalDir + "）。\n" +
          "素材图库和工程文件将被保留。"
        : "Do you also want to delete user configuration files and local cache?\n\n" +
          "Choosing Yes removes application settings, the registered library list, desktop history (" + nativeConfigDir + "), Web UI history and the CUDA smart-crop tuning cache (" + nativeLocalDir + ").\n" +
          "Tile libraries and project files are kept.";
    var answer = QMessageBox.question("removeUserConfig", title, message,
                                      QMessageBox.Yes | QMessageBox.No, QMessageBox.No);
    if (answer == QMessageBox.Yes)
        removeUserConfigFiles();
}

function Controller()
{
    installer.uninstallationStarted.connect(onUninstallationStarted);
    installer.uninstallationFinished.connect(onUninstallationFinished);
}
