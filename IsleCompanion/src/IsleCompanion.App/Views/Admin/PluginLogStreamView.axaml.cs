using System.Collections.Specialized;
using Avalonia.Controls;
using Avalonia.Threading;
using IsleCompanion.App.ViewModels.Admin;

namespace IsleCompanion.App.Views.Admin;

public partial class PluginLogStreamView : UserControl
{
    public PluginLogStreamView()
    {
        InitializeComponent();
        DataContextChanged += OnDataContextChanged;
    }

    // Auto-scrolls to the newest line as it arrives — plain ItemsControl
    // in a ScrollViewer doesn't do this on its own, and a "tail -f" style
    // viewer that silently stops following new content the moment
    // something scrolls it isn't very useful. Subscribed via
    // CollectionChanged directly on the ViewModel's LogLines rather than
    // any XAML-only mechanism, since Avalonia has no built-in
    // "auto-scroll on item add" behavior for ItemsControl.
    private void OnDataContextChanged(object? sender, EventArgs e)
    {
        if (DataContext is PluginLogStreamViewModel vm)
        {
            vm.LogLines.CollectionChanged -= OnLogLinesChanged; // avoid a duplicate subscription if this fires more than once for the same vm
            vm.LogLines.CollectionChanged += OnLogLinesChanged;
        }
    }

    private void OnLogLinesChanged(object? sender, NotifyCollectionChangedEventArgs e)
    {
        // Dispatcher.Post rather than a direct call — the ScrollViewer's
        // content hasn't necessarily finished re-measuring for the newly
        // added item yet at the moment this event fires; posting lets
        // that layout pass complete first so ScrollToEnd() lands on the
        // actual new bottom, not the previous one.
        Dispatcher.UIThread.Post(() => LogScrollViewer.ScrollToEnd());
    }
}
