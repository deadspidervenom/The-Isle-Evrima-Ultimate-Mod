using Avalonia.Controls;
using IsleCompanion.App.ViewModels.Admin;

namespace IsleCompanion.App.Views.Admin;

public partial class AdminKillfeedView : UserControl
{
    public AdminKillfeedView()
    {
        InitializeComponent();
    }

    /// <summary>
    /// The kill-feed query is a whole-file scan server-side, so it is not
    /// run on connect like most panels do. Loading on first attach means an
    /// admin who never opens this panel never costs the server the scan,
    /// while an admin who does open it gets data without having to press
    /// Search first. AdminKillfeedViewModel.EnsureLoaded is idempotent, so
    /// re-attaching (tab switches) doesn't re-query.
    /// </summary>
    protected override void OnAttachedToVisualTree(Avalonia.VisualTreeAttachmentEventArgs e)
    {
        base.OnAttachedToVisualTree(e);
        (DataContext as AdminKillfeedViewModel)?.EnsureLoaded();
    }
}
