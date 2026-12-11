using System;
using System.Linq;
using Avalonia.Controls;
using Avalonia.Interactivity;
using Avalonia.Platform.Storage;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Admin;

namespace IsleCompanion.App.Views.Admin;

public partial class DinoCreationView : UserControl
{
    public DinoCreationView()
    {
        InitializeComponent();

        // The picker lives in the code-behind because StorageProvider comes
        // off the TopLevel — reaching for a window from a view model would
        // mean either a dialog service this app doesn't have or the view
        // model knowing about windows. Reading the file is all that happens
        // here; parsing and validation are the view model's.
        ImportButton.Click += OnImportClick;
    }

    private async void OnImportClick(object? sender, RoutedEventArgs e)
    {
        if (DataContext is not DinoCreationViewModel vm) return;

        var top = TopLevel.GetTopLevel(this);
        if (top?.StorageProvider is null) return;

        try
        {
            var files = await top.StorageProvider.OpenFilePickerAsync(new FilePickerOpenOptions
            {
                Title = "Import a dino snapshot",
                AllowMultiple = false,
                FileTypeFilter = new[]
                {
                    new FilePickerFileType("Dino snapshot (.json)") { Patterns = new[] { "*.json" } },
                },
            });

            var file = files.FirstOrDefault();
            if (file is null) return;

            await using var stream = await file.OpenReadAsync();
            using var reader = new System.IO.StreamReader(stream);
            var json = await reader.ReadToEndAsync();

            vm.LoadSnapshotJson(file.Name, json);
        }
        catch (Exception ex)
        {
            // Caught rather than allowed to escape: this is an async void
            // event handler, so an exception here would go straight to the
            // unhandled handler and take the app down — the same shape of
            // failure the map's brush bug had.
            AppLogger.Warn("[DinoCreation] Import failed", ex);
        }
    }
}
