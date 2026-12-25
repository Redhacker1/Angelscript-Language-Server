shared abstract class Animator : INativeBridge
{
    Animator()
    {
        internal_AddAnimProxy(this);
    }

    ~Animator()
    {
        print("Destroying Script-side Animator");
        internal_DelAnimProxy(this);
    }

    void animate(ISceneNode@ node, uint timeMS)
    {
        print("Base Animator.animate() called - should be overridden!");
    }

    IAnimator @opImplCast()
    {
        return internal_GetAnimProxy(this);
    }

    IAnimator@ opCast()
    {
        return internal_GetAnimProxy(this);
    }
}