target_sources(MosaicraftDesktopLogic PRIVATE
    LibraryDialog.cpp
    LibraryDialog.h
    LibraryWindowDialog.cpp
    LibraryWindowDialog.h
    MainWindowLibraryPage.cpp
    LibraryPageData.h
    MainWindowLibraryActions.cpp
    MainWindowLibraryBuild.cpp
    MainWindowLibraryCards.cpp
    MainWindowLibraryErrors.cpp
    MainWindowLibraryOverview.cpp
    MainWindowLibrarySummaries.cpp
    MainWindowLibraryTasks.cpp
    MainWindowLibraryReport.cpp

    materials/LibraryMaterialsWidget.cpp
    materials/LibraryMaterialsWidget.h
    materials/MaterialModels.h
    materials/MaterialModels.cpp
    materials/MaterialTileDelegate.cpp
    materials/MainWindowLibraryMaterials.cpp

    settings/LibrarySettingsWidget.cpp
    settings/LibrarySettingsWidget.h

    stitch/LibraryStitchWidget.cpp
    stitch/LibraryStitchWidget.h
    stitch/LibraryStitchPreview.cpp
    stitch/LibraryStitchPopout.cpp
    stitch/LibraryStitchExport.cpp
    stitch/StitchCanvasItem.h
    stitch/MainWindowLibraryStitch.cpp

    widgets/LibraryCardWidget.cpp
    widgets/LibraryCardWidget.h
    widgets/LibraryColorWidgets.cpp
    widgets/LibraryColorWidgets.h
    widgets/LibraryIcons.cpp
    widgets/LibraryIcons.h
)
