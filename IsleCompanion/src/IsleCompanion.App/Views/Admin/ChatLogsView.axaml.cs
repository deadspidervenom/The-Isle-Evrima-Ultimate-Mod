using System.Collections.Specialized;
using Avalonia.Controls;
using Avalonia.Threading;
using IsleCompanion.App.ViewModels.Admin;

namespace IsleCompanion.App.Views.Admin;

public partial class ChatLogsView : UserControl
{
    public ChatLogsView()
    {
        InitializeComponent();
        DataContextChanged += OnDataContextChanged;
    }

    // Same auto-scroll reasoning as PluginLogStreamView.axaml.cs — plain
    // ItemsControl in a ScrollViewer has no built-in "follow new content"
    // behavior in Avalonia, so this wires it up by hand off the
    // ViewModel's own collection.
    private void OnDataContextChanged(object? sender, EventArgs e)
    {
        if (DataContext is ChatLogsViewModel vm)
        {
            vm.Entries.CollectionChanged -= OnEntriesChanged; // avoid a duplicate subscription if this fires more than once for the same vm
            vm.Entries.CollectionChanged += OnEntriesChanged;
        }
    }

    private void OnEntriesChanged(object? sender, NotifyCollectionChangedEventArgs e)
    {
        // Dispatcher.Post rather than a direct call — lets the layout pass
        // for the newly added row complete before ScrollToEnd() runs (same
        // reasoning as PluginLogStreamView.axaml.cs).
        Dispatcher.UIThread.Post(() => LogScrollViewer.ScrollToEnd());
    }
}
