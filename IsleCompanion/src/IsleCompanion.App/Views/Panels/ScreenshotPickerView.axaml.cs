using System;
using System.Linq;
using Avalonia.Controls;
using Avalonia.Interactivity;
using Avalonia.Platform.Storage;
using IsleCompanion.App.Services;
using IsleCompanion.App.ViewModels.Panels;

namespace IsleCompanion.App.Views.Panels;

public partial class ScreenshotPickerView : UserControl
{
    public ScreenshotPickerView()
    {
        InitializeComponent();

        // The picker lives in the code-behind because StorageProvider comes off the TopLevel (same reasoning as
        // DinoCreationView): reading the file is all that happens here; validation and the upload are the view model's.
        UploadButton.Click += OnUploadClick;
    }

    private async void OnUploadClick(object? sender, RoutedEventArgs e)
    {
        if (DataContext is not ScreenshotPickerViewModel vm) return;

        var top = TopLevel.GetTopLevel(this);
        if (top?.StorageProvider is null) return;

        try
        {
            var files = await top.StorageProvider.OpenFilePickerAsync(new FilePickerOpenOptions
            {
                Title = "Choose a skin screenshot",
                AllowMultiple = false,
                FileTypeFilter = new[]
                {
                    new FilePickerFileType("Images (png, jpg, webp, gif)") { Patterns = new[] { "*.png", "*.jpg", "*.jpeg", "*.webp", "*.gif" } },
                },
            });

            var file = files.FirstOrDefault();
            if (file is null) return;

            await using var stream = await file.OpenReadAsync();
            using var ms = new System.IO.MemoryStream();
            await stream.CopyToAsync(ms);
            await vm.UploadAsync(file.Name, ms.ToArray());
        }
        catch (Exception ex)
        {
            // async void event handler: never let an exception escape (it would take the app down).
            AppLogger.Warn("[ScreenshotPicker] File picker failed", ex);
        }
    }
}
