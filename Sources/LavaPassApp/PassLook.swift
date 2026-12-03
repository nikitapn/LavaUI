import LavaUI

struct PassLook {
    let theme: Theme
    let accent: Theme.Tone
    let success: Theme.Tone
    let warning: Theme.Tone
    let danger: Theme.Tone

    init(system: Theme) {
        var theme = system
        theme.panel = system.panel.mixed(with: system.border, 0.16)
        theme.textSecondary = system.textSecondary.mixed(with: system.textPrimary, 0.16)
        theme.textMuted = system.textMuted.mixed(with: system.textPrimary, 0.12)
        theme.cornerRadius = 18
        self.theme = theme
        accent = theme.accentTone
        success = theme.successTone
        warning = theme.warningTone
        danger = theme.dangerTone
    }

    var subtleBorder: Color { theme.border.mixed(with: theme.background, 0.22) }

    var windowControls: WindowControlsStyle {
        WindowControlsStyle(size: 13, close: danger.solid.lightened(0.28),
                            minimize: warning.solid.lightened(0.28), maximize: success.solid.lightened(0.28))
    }
}
