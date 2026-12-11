using System.Threading.Tasks;
using Avalonia.Media.Imaging;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using IsleCompanion.App.Services;
using IsleCompanion.App.Utils;
using IsleCompanion.App.Views.Panels;

namespace IsleCompanion.App.ViewModels.Panels;

/// <summary>
/// What every skin tile binds to for its optional picture or video. Built from the preset's
/// reference - an "etum:..." file hosted on the ETUM server (primary), an http(s) image link (Imgur etc.), or a YouTube
/// link - it loads lazily, and only if there is one, then exposes <see cref="Image"/>. An animated GIF plays by swapping
/// that image on a timer that dies with the holder. A YouTube link shows the video's thumbnail with a Watch button that
/// plays it in a sandboxed embedded player (see SkinVideoWindow/SkinVideoServer). A tile with nothing attached has ShowTile == false and renders exactly as it always did.
/// </summary>
public sealed partial class SkinScreenshotHolder : ObservableObject
{
    public string? Url { get; }

    /// <summary>True when <see cref="Url"/> is a YouTube link (a video, not a picture).</summary>
    public bool IsVideo { get; }
    /// <summary>The validated 11-character YouTube video id - the ONLY thing the player is ever built from.</summary>
    public string? VideoId { get; }

    [ObservableProperty] private Bitmap? _image;

    public bool HasImage => Image is not null;

    /// <summary>Show the tile's picture area: there is a picture, or a video to offer.</summary>
    public bool ShowTile => HasImage || IsVideo;

    partial void OnImageChanged(Bitmap? value)
    {
        OnPropertyChanged(nameof(HasImage));
        OnPropertyChanged(nameof(ShowTile));
    }

    public SkinScreenshotHolder(string? url)
    {
        Url = string.IsNullOrWhiteSpace(url) ? null : url.Trim();
        string? imageSource = Url;
        if (Url is not null && YouTubeLink.TryGetVideoId(Url, out var id))
        {
            IsVideo = true;
            VideoId = id;
            imageSource = YouTubeLink.ThumbnailUrl(id);
        }
        if (imageSource is not null) _ = LoadAsync(imageSource);
    }

    private async Task LoadAsync(string source)
    {
        var shot = await SkinScreenshotCache.GetAsync(source).ConfigureAwait(false);
        if (shot is null) return;
        Dispatcher.UIThread.Post(() =>
        {
            Image = shot.Still;
            if (shot.IsAnimated) GifPlayer.Start(this, shot, static (h, frame) => h.Image = frame);
        });
    }

    [RelayCommand]
    private void OpenVideo()
    {
        if (VideoId is not null) SkinVideoWindow.Open(VideoId);
    }
}
