using Avalonia.Controls;
using IsleCompanion.App.ViewModels.Panels;
using System.ComponentModel;

namespace IsleCompanion.App.Views.Panels;

public partial class ContentCreatorViewerView : UserControl
{
    private LoginPromptWindow? _loginPromptWindow;

    public ContentCreatorViewerView()
    {
        InitializeComponent();
        DataContextChanged += OnDataContextChanged;
        DetachedFromVisualTree += (_, _) =>
        {
            // Prevents an orphaned login prompt window if the user clicks
            // Back (closing this viewer) while it's still showing.
            _loginPromptWindow?.Close();
            _loginPromptWindow = null;
        };
    }

    private void OnDataContextChanged(object? sender, EventArgs e)
    {
        if (DataContext is ContentCreatorViewerViewModel vm)
        {
            vm.PropertyChanged += OnViewModelPropertyChanged;
            UpdateLoginPromptWindow(vm); // catch the initial ShowLoginPrompt=true state
        }
    }

    private void OnViewModelPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(ContentCreatorViewerViewModel.ShowLoginPrompt) &&
            DataContext is ContentCreatorViewerViewModel vm)
        {
            UpdateLoginPromptWindow(vm);
        }
    }

    /// <summary>
    /// Shows/hides the login prompt as a REAL separate window — see
    /// LoginPromptWindow's own doc comment for why an in-place overlay
    /// doesn't work here (native webview content always paints on top of
    /// regular Avalonia elements in the same window, regardless of XAML
    /// z-order).
    /// </summary>
    private void UpdateLoginPromptWindow(ContentCreatorViewerViewModel vm)
    {
        if (vm.ShowLoginPrompt)
        {
            if (_loginPromptWindow is not null) return; // already showing

            _loginPromptWindow = new LoginPromptWindow { DataContext = vm };
            _loginPromptWindow.Closed += (_, _) => _loginPromptWindow = null;

            var owner = TopLevel.GetTopLevel(this) as Window;
            if (owner is not null)
                _loginPromptWindow.Show(owner);
            else
                _loginPromptWindow.Show();
        }
        else
        {
            _loginPromptWindow?.Close();
            _loginPromptWindow = null;
        }
    }

    /// <summary>
    /// Forwards to ViewModel.OnNavigationCompleted with the webview's OWN
    /// current Source rather than any field off the event args — see the
    /// ViewModel's own doc comment for why (uncertain confirmed API
    /// surface for WebViewNavigationCompletedEventArgs beyond IsSuccess;
    /// Source is documented as always available on the control itself).
    /// </summary>
    private void WebView_NavigationCompleted(object? sender, WebViewNavigationCompletedEventArgs e)
    {
        if (DataContext is not ContentCreatorViewerViewModel vm) return;
        if (sender is NativeWebView webView)
            vm.OnNavigationCompleted(webView.Source);
    }

    /// <summary>Forwards YouTube/Twitch player-state messages — see ViewModel.OnWebMessage.</summary>
    private void WebView_WebMessageReceived(object? sender, WebMessageReceivedEventArgs e)
    {
        // e.Body is nullable (a malformed/empty postMessage call could hand
        // us null) while OnWebMessage expects a real string — nothing to
        // parse from a null body anyway, so just drop it rather than
        // forwarding a null.
        if (e.Body is not null && DataContext is ContentCreatorViewerViewModel vm)
            vm.OnWebMessage(e.Body);
    }
}
