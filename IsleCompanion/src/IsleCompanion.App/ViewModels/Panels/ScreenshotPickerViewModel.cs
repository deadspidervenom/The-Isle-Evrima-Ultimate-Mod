using System;
using System.Threading.Tasks;
using Avalonia.Media.Imaging;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;
using IsleCompanion.App.Utils;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// The admin-side "give this skin a picture" control, shared by the Shop Editor and the Content
/// Creators editor. PRIMARY: <see cref="UploadAsync"/> stores the image on the ETUM server itself and puts the
/// returned "etum:..." reference in <see cref="Url"/>. OPTIONAL: paste a direct link (Imgur, or any host you control).
/// <see cref="PreviewCommand"/> fetches whatever <see cref="Url"/> holds so a typo or dead link shows up before saving;
/// a GIF previews animated. The owning form just reads <see cref="Url"/> when it saves ("" removes the screenshot).
/// </summary>
public sealed partial class ScreenshotPickerViewModel : ObservableObject
{
    public const int MaxUploadBytes = 4 * 1024 * 1024;

    private readonly ConnectionService _connection;
    private int _version;
    private IDisposable? _player;

    [ObservableProperty] private string _url = string.Empty;
    [ObservableProperty] private Bitmap? _preview;
    [ObservableProperty] private string _status = string.Empty;
    [ObservableProperty] private bool _isBusy;

    public bool HasPreview => Preview is not null;
    partial void OnPreviewChanged(Bitmap? value) => OnPropertyChanged(nameof(HasPreview));

    public ScreenshotPickerViewModel(ConnectionService connection) => _connection = connection;

    /// <summary>Back to "no screenshot" (a new, empty form).</summary>
    public void Clear() => Load(null, autoPreview: false);

    /// <summary>Loads an existing record's reference into the box, and shows it (it's cached after the first fetch).</summary>
    public void Load(string? url, bool autoPreview = true)
    {
        _version++;
        _player?.Dispose();
        _player = null;
        Url = url ?? string.Empty;
        Preview = null;
        Status = string.Empty;
        if (autoPreview && !string.IsNullOrWhiteSpace(Url)) _ = PreviewAsync();
    }

    [RelayCommand]
    private async Task PreviewAsync()
    {
        var url = (Url ?? string.Empty).Trim();
        var version = ++_version;
        _player?.Dispose();
        _player = null;
        if (url.Length == 0)
        {
            Preview = null;
            Status = "No image entered.";
            return;
        }
        Status = "Loading image…";
        // A YouTube link is a video: preview its thumbnail (players see that plus a Watch button).
        var isVideo = YouTubeLink.TryGetVideoId(url, out var videoId);
        var shot = await SkinScreenshotCache.GetAsync(isVideo ? YouTubeLink.ThumbnailUrl(videoId) : url).ConfigureAwait(false);
        Dispatcher.UIThread.Post(() =>
        {
            if (version != _version) return;          // a newer preview/edit superseded this one
            Preview = shot?.Still;
            if (shot is { IsAnimated: true })
                _player = GifPlayer.Start(this, shot, static (p, frame) => p.Preview = frame);
            Status = shot is null
                ? (isVideo ? "Couldn't load that video's thumbnail — check the YouTube link."
                           : "Couldn't load that image — check the link (a direct link to a png/jpg/webp/gif under 8 MB), or upload the file instead.")
                : (isVideo ? "YouTube video — players see this thumbnail and a Watch button that plays it in an embedded player." : "Image loaded.");
        });
    }

    /// <summary>Uploads a picked file to the ETUM server and fills <see cref="Url"/> with the reference it returns. The file picker is the view's job (it needs the window).</summary>
    public async Task UploadAsync(string fileName, byte[] bytes)
    {
        if (bytes.Length == 0) { Status = "That file is empty."; return; }
        if (bytes.Length > MaxUploadBytes) { Status = "That image is over the 4 MB limit — shrink it first."; return; }

        IsBusy = true;
        try
        {
            Status = $"Uploading {fileName}…";
            var (reference, error) = await _connection.UploadSkinImageAsync(bytes).ConfigureAwait(false);
            if (reference is null)
            {
                var msg = error switch
                {
                    "NOT_ADMIN"        => "You're not an admin on this server.",
                    "BAD_IMAGE"        => "That file isn't a png, jpg, gif or webp image.",
                    "IMAGE_TOO_LARGE"  => "The server refused that image: over 4 MB.",
                    "TOO_MANY_UPLOADS" => "The server is busy with other uploads — try again in a moment.",
                    "WRITE_FAILED"     => "The server couldn't save that image to its disk.",
                    _                  => "Upload failed — check the connection and try again.",
                };
                Dispatcher.UIThread.Post(() => Status = msg);
                return;
            }
            Dispatcher.UIThread.Post(() => Url = reference);
            await PreviewAsync().ConfigureAwait(false);
            Dispatcher.UIThread.Post(() => Status = "Image uploaded — Save to attach it.");
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[ScreenshotPicker] Upload failed", ex);
            Dispatcher.UIThread.Post(() => Status = "Upload failed — check the log.");
        }
        finally { Dispatcher.UIThread.Post(() => IsBusy = false); }
    }
}
